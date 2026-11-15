#include "mruby.h"
#include "gzip.h"
#include "mruby/value.h"
#include "mruby/string.h"
#include "mruby/class.h"
#include "mruby/data.h"
#include "mruby/variable.h"
#include "mruby/array.h"

#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <zlib.h>

#define WINDOW_BITS_DEFLATE 15
#define WINDOW_BITS_GZIP    (15 + 16)
#define WINDOW_BITS_AUTO    (15 + 16 + 16)

static struct RClass *
mrb_zlib_error_class(mrb_state *mrb, int err)
{
  const char *name = err == Z_BUF_ERROR ? "BufError" :
      err == Z_DATA_ERROR ? "DataError" :
      err == Z_NEED_DICT ? "NeedDict" :
      err == Z_STREAM_ERROR ? "StreamError" : "Error";
  return mrb_class_get_under(mrb, mrb_module_get(mrb, "Zlib"), name);
}

static void
mrb_zlib_raise(mrb_state *mrb, z_streamp strm, int err, int (*strmEnd)(z_streamp))
{
  char msg[256];

  snprintf(msg, sizeof(msg), "zlib error (%d): %s", err, strm->msg ? strm->msg : "");
  if (strmEnd) {
    strmEnd(strm);
  }
  mrb_raise(mrb, mrb_zlib_error_class(mrb, err), msg);
}

static mrb_value
mrb_zlib_compress(mrb_state *mrb, mrb_value self, int windowbits)
{
  mrb_value data, arg;
  z_stream strm;
  int ret;
  mrb_int level = Z_DEFAULT_COMPRESSION;

  strm.zalloc = Z_NULL;
  strm.zfree  = Z_NULL;
  strm.opaque = Z_NULL;

  mrb_get_args(mrb, "S|i", &arg, &level);

  ret = deflateInit2(&strm, (int)level,
      Z_DEFLATED, windowbits, 8, Z_DEFAULT_STRATEGY);
  if (ret != Z_OK){
    mrb_zlib_raise(mrb, &strm, ret, NULL);
  }

  data = mrb_str_buf_new(mrb, deflateBound(&strm, RSTRING_LEN(arg)));

  strm.next_in = (Bytef *) RSTRING_PTR(arg);
  strm.avail_in = RSTRING_LEN(arg);
  strm.next_out = (Bytef *) RSTRING_PTR(data);
  strm.avail_out = RSTRING_CAPA(data);

  while (1) {
    ret = deflate(&strm, Z_FINISH);
    if (ret == Z_OK) {
      data = mrb_str_resize(mrb, data, RSTRING_CAPA(data) * 2);
      strm.next_out = (Bytef *) RSTRING_PTR(data) + strm.total_out;
      strm.avail_out = RSTRING_CAPA(data) - strm.total_out;
    } else if (ret == Z_STREAM_END) {
      data = mrb_str_resize(mrb, data, strm.total_out);
      ret = deflateEnd(&strm);
      if (ret != Z_OK) {
        mrb_zlib_raise(mrb, &strm, ret, NULL);
      }
      break;
    } else {
      mrb_zlib_raise(mrb, &strm, ret, deflateEnd);
    }
  }

  return data;
}

static mrb_value
mrb_zlib_deflate(mrb_state *mrb, mrb_value self)
{
  return mrb_zlib_compress(mrb, self, WINDOW_BITS_DEFLATE);
}

static mrb_value
mrb_zlib_gzip(mrb_state *mrb, mrb_value self)
{
  return mrb_zlib_compress(mrb, self, WINDOW_BITS_GZIP);
}

static mrb_value
mrb_zlib_inflate(mrb_state *mrb, mrb_value self)
{
  mrb_value arg;
  z_stream strm;
  int ret;

  mrb_get_args(mrb, "S", &arg);

  // Copy the compressed INPUT into a plain C buffer up front, and inflate into a
  // separate C heap buffer, creating the mruby result String only once at the end.
  //
  // The previous implementation kept zlib's next_in = RSTRING_PTR(arg) and
  // next_out = RSTRING_PTR(output) live ACROSS mrb_str_buf_new / mrb_str_resize
  // calls inside the inflate loop. Those mruby allocations can trigger GC and
  // move/realloc string storage, leaving zlib's raw pointers dangling. Under
  // mruby 4.0.0's object-shape / GC changes this manifested as intermittent
  // STATUS_HEAP_CORRUPTION and zlib Adler-checksum mismatches. Keeping every byte
  // buffer in C memory for the duration of inflate removes mruby's GC from the
  // hot path entirely.
  size_t in_len = (size_t)RSTRING_LEN(arg);
  unsigned char *in_buf = (unsigned char *)mrb_malloc(mrb, in_len > 0 ? in_len : 1);
  memcpy(in_buf, RSTRING_PTR(arg), in_len);

  strm.zalloc = Z_NULL;
  strm.zfree  = Z_NULL;
  strm.opaque = Z_NULL;
  strm.next_in = (Bytef *)in_buf;
  strm.avail_in = (uInt)in_len;

  ret = inflateInit2(&strm, WINDOW_BITS_AUTO);
  if (ret != Z_OK) {
    mrb_free(mrb, in_buf);
    mrb_zlib_raise(mrb, &strm, ret, NULL);
  }

  size_t out_cap = (in_len > 0 ? in_len : 1) * 2;
  size_t out_len = 0;
  unsigned char *out_buf = (unsigned char *)mrb_malloc(mrb, out_cap);

  for (;;) {
    if (out_cap - out_len < 64) {
      size_t new_cap = out_cap * 2;
      out_buf = (unsigned char *)mrb_realloc(mrb, out_buf, new_cap);
      out_cap = new_cap;
    }

    strm.next_out = (Bytef *)(out_buf + out_len);
    strm.avail_out = (uInt)(out_cap - out_len);

    ret = inflate(&strm, Z_NO_FLUSH);
    out_len = (size_t)strm.total_out;

    if (ret == Z_STREAM_END) {
      break;
    }
    if (ret != Z_OK && ret != Z_BUF_ERROR) {
      char msg[256];
      snprintf(msg, sizeof(msg), "zlib error (%d): %s", ret, strm.msg ? strm.msg : "");
      inflateEnd(&strm);
      mrb_free(mrb, in_buf);
      mrb_free(mrb, out_buf);
      mrb_raise(mrb, mrb_zlib_error_class(mrb, ret), msg);
    }
    if (ret == Z_BUF_ERROR && strm.avail_in == 0) {
      inflateEnd(&strm);
      mrb_free(mrb, in_buf);
      mrb_free(mrb, out_buf);
      mrb_raise(mrb, mrb_zlib_error_class(mrb, Z_BUF_ERROR), "buffer error");
    }
  }

  inflateEnd(&strm);
  mrb_free(mrb, in_buf);

  mrb_value result = mrb_str_new(mrb, (const char *)out_buf, out_len);
  mrb_free(mrb, out_buf);
  return result;
}

static mrb_value
mrb_zlib_crc32(mrb_state *mrb, mrb_value self)
{
  mrb_value data;
  mrb_int initial = 0;
  uLong crc = 0L;
  int nargs;

  nargs = mrb_get_args(mrb, "S|i", &data, &initial);
  if (nargs < 2) {
    crc = crc32(0L, Z_NULL, 0);
  } else {
    crc = (uLong)initial;
  }

  crc = crc32(crc, (Bytef *) RSTRING_PTR(data), (uInt) RSTRING_LEN(data));
  return mrb_int_value(mrb, (mrb_int)crc);
}

static mrb_value
mrb_zlib_adler32(mrb_state *mrb, mrb_value self)
{
  mrb_value data;
  mrb_int initial = 1;
  mrb_get_args(mrb, "S|i", &data, &initial);
  return mrb_int_value(mrb, (mrb_int)adler32((uLong)initial,
      (Bytef *)RSTRING_PTR(data), (uInt)RSTRING_LEN(data)));
}

typedef struct {
  z_stream stream;
  int compress;
  int closed;
  int finished;
  uInt output_capacity;
  int window_bits;
} mrb_zlib_stream;

static void
mrb_zlib_stream_free(mrb_state *mrb, void *ptr)
{
  mrb_zlib_stream *state = ptr;
  if (!state) return;
  if (!state->closed) {
    if (state->compress) deflateEnd(&state->stream);
    else inflateEnd(&state->stream);
  }
  mrb_free(mrb, state);
}

static const mrb_data_type mrb_zlib_stream_type = {"Zlib::ZStream", mrb_zlib_stream_free};

static mrb_zlib_stream *
mrb_zlib_stream_get(mrb_state *mrb, mrb_value self)
{
  mrb_zlib_stream *state = DATA_GET_PTR(mrb, self, &mrb_zlib_stream_type, mrb_zlib_stream);
  if (!state || state->closed) {
    mrb_raise(mrb, mrb_zlib_error_class(mrb, Z_OK), "stream is not ready");
  }
  return state;
}

static mrb_value
mrb_zlib_stream_initialize(mrb_state *mrb, mrb_value self)
{
  mrb_int level = Z_DEFAULT_COMPRESSION, bits = 15, memory = 8, strategy = Z_DEFAULT_STRATEGY;
  int compress = mrb_obj_is_kind_of(mrb, self, mrb_class_get_under(mrb, mrb_module_get(mrb, "Zlib"), "Deflate"));
  if (compress) mrb_get_args(mrb, "|iiii", &level, &bits, &memory, &strategy);
  else mrb_get_args(mrb, "|i", &bits);
  mrb_zlib_stream *state = mrb_calloc(mrb, 1, sizeof(*state));
  state->compress = compress;
  state->window_bits = (int)bits;
  int ret = compress ? deflateInit2(&state->stream, (int)level, Z_DEFLATED, (int)bits, (int)memory, (int)strategy)
      : inflateInit2(&state->stream, (int)bits);
  if (ret != Z_OK) {
    mrb_free(mrb, state);
    mrb_raise(mrb, mrb_zlib_error_class(mrb, ret), "stream initialization failed");
  }
  mrb_zlib_stream_free(mrb, DATA_PTR(self));
  mrb_data_init(self, state, &mrb_zlib_stream_type);
  return self;
}

static mrb_value
mrb_zlib_stream_process(mrb_state *mrb, mrb_value self, mrb_value input, int flush)
{
  mrb_zlib_stream *state = mrb_zlib_stream_get(mrb, self);
  mrb_value result = mrb_str_new(mrb, NULL, 0);
  if (!state->compress && state->finished) {
    if (!mrb_nil_p(input)) {
      mrb_value unused = mrb_iv_get(mrb, self, mrb_intern_lit(mrb, "@unused_input"));
      if (mrb_nil_p(unused)) unused = mrb_str_new(mrb, NULL, 0);
      mrb_str_cat(mrb, unused, RSTRING_PTR(input), RSTRING_LEN(input));
      mrb_iv_set(mrb, self, mrb_intern_lit(mrb, "@unused_input"), unused);
    }
    return result;
  }
  size_t length = mrb_nil_p(input) ? 0 : (size_t)RSTRING_LEN(input);
  unsigned char *bytes = mrb_malloc(mrb, length ? length : 1);
  if (length) memcpy(bytes, RSTRING_PTR(input), length);
  state->stream.next_in = bytes;
  state->stream.avail_in = (uInt)length;
  int ret = Z_OK;
  do {
    unsigned char output[4096];
    uInt capacity = state->output_capacity && state->output_capacity < sizeof(output)
        ? state->output_capacity : sizeof(output);
    state->stream.next_out = output;
    state->stream.avail_out = capacity;
    ret = state->compress ? deflate(&state->stream, flush) : inflate(&state->stream, flush);
    size_t produced = capacity - state->stream.avail_out;
    if (produced) mrb_str_cat(mrb, result, (const char *)output, produced);
    if (ret == Z_STREAM_END) {
      state->finished = 1;
      if (!state->compress && state->stream.avail_in) {
        mrb_iv_set(mrb, self, mrb_intern_lit(mrb, "@unused_input"),
            mrb_str_new(mrb, (const char *)state->stream.next_in, state->stream.avail_in));
      }
      break;
    }
    if (ret != Z_OK || (state->stream.avail_in == 0 && state->stream.avail_out != 0)) break;
  } while (1);
  state->stream.next_in = Z_NULL;
  state->stream.avail_in = 0;
  state->stream.next_out = Z_NULL;
  state->stream.avail_out = 0;
  state->output_capacity = 0;
  mrb_free(mrb, bytes);
  if (ret != Z_OK && ret != Z_STREAM_END && !(ret == Z_BUF_ERROR && flush != Z_FINISH)) {
    mrb_raise(mrb, mrb_zlib_error_class(mrb, ret), "stream processing failed");
  }
  if (flush == Z_FINISH && !state->finished) {
    mrb_raise(mrb, mrb_zlib_error_class(mrb, Z_BUF_ERROR), "buffer error");
  }
  mrb_value buffered = mrb_iv_get(mrb, self, mrb_intern_lit(mrb, "@buffered_output"));
  if (!mrb_nil_p(buffered)) {
    mrb_str_cat(mrb, buffered, RSTRING_PTR(result), RSTRING_LEN(result));
    mrb_iv_set(mrb, self, mrb_intern_lit(mrb, "@buffered_output"), mrb_nil_value());
    return buffered;
  }
  return result;
}

static mrb_value
mrb_zlib_stream_append(mrb_state *mrb, mrb_value self)
{
  mrb_value input;
  mrb_get_args(mrb, "S", &input);
  mrb_value output = mrb_zlib_stream_process(mrb, self, input, Z_NO_FLUSH);
  mrb_iv_set(mrb, self, mrb_intern_lit(mrb, "@buffered_output"), output);
  return self;
}

static mrb_value
mrb_zlib_stream_deflate(mrb_state *mrb, mrb_value self)
{
  mrb_value input;
  mrb_int flush = Z_NO_FLUSH;
  mrb_get_args(mrb, "o|i", &input, &flush);
  if (!mrb_nil_p(input)) input = mrb_ensure_string_type(mrb, input);
  return mrb_zlib_stream_process(mrb, self, input, mrb_nil_p(input) ? Z_FINISH : (int)flush);
}

static mrb_value
mrb_zlib_stream_inflate(mrb_state *mrb, mrb_value self)
{
  mrb_value input;
  mrb_get_args(mrb, "o", &input);
  if (!mrb_nil_p(input)) input = mrb_ensure_string_type(mrb, input);
  return mrb_zlib_stream_process(mrb, self, input, mrb_nil_p(input) ? Z_FINISH : Z_NO_FLUSH);
}

static mrb_value
mrb_zlib_stream_finish(mrb_state *mrb, mrb_value self)
{
  mrb_get_args(mrb, "");
  mrb_zlib_stream *state = mrb_zlib_stream_get(mrb, self);
  if (!state->compress && state->finished) {
    mrb_value unused = mrb_iv_get(mrb, self, mrb_intern_lit(mrb, "@unused_input"));
    mrb_value buffered = mrb_iv_get(mrb, self, mrb_intern_lit(mrb, "@buffered_output"));
    mrb_iv_set(mrb, self, mrb_intern_lit(mrb, "@unused_input"), mrb_nil_value());
    mrb_iv_set(mrb, self, mrb_intern_lit(mrb, "@buffered_output"), mrb_nil_value());
    if (!mrb_nil_p(buffered)) {
      if (!mrb_nil_p(unused)) mrb_str_cat(mrb, buffered, RSTRING_PTR(unused), RSTRING_LEN(unused));
      return buffered;
    }
    return mrb_nil_p(unused) ? mrb_str_new(mrb, NULL, 0) : unused;
  }
  return mrb_zlib_stream_process(mrb, self, mrb_nil_value(), Z_FINISH);
}

static mrb_value
mrb_zlib_stream_flush(mrb_state *mrb, mrb_value self)
{
  mrb_int flush = Z_SYNC_FLUSH;
  mrb_get_args(mrb, "|i", &flush);
  return mrb_zlib_stream_process(mrb, self, mrb_nil_value(), (int)flush);
}

static mrb_value
mrb_zlib_stream_reset(mrb_state *mrb, mrb_value self)
{
  mrb_zlib_stream *state = mrb_zlib_stream_get(mrb, self);
  int ret = state->compress ? deflateReset(&state->stream) : inflateReset(&state->stream);
  if (ret != Z_OK) mrb_raise(mrb, mrb_zlib_error_class(mrb, ret), "stream reset failed");
  state->finished = 0;
  state->output_capacity = 0;
  mrb_iv_set(mrb, self, mrb_intern_lit(mrb, "@unused_input"), mrb_nil_value());
  mrb_iv_set(mrb, self, mrb_intern_lit(mrb, "@buffered_output"), mrb_nil_value());
  return mrb_nil_value();
}

static mrb_value
mrb_zlib_stream_close(mrb_state *mrb, mrb_value self)
{
  mrb_zlib_stream *state = mrb_zlib_stream_get(mrb, self);
  if (state->compress && !state->finished && state->window_bits > 0) {
    int reset = deflateReset(&state->stream);
    if (reset != Z_OK) mrb_raise(mrb, mrb_zlib_error_class(mrb, reset), "stream reset failed");
  }
  int ret = state->compress ? deflateEnd(&state->stream) : inflateEnd(&state->stream);
  state->closed = 1;
  if (ret != Z_OK) mrb_raise(mrb, mrb_zlib_error_class(mrb, ret), "stream close failed");
  return mrb_nil_value();
}

static mrb_value
mrb_zlib_stream_closed(mrb_state *mrb, mrb_value self)
{
  mrb_zlib_stream *state = DATA_GET_PTR(mrb, self, &mrb_zlib_stream_type, mrb_zlib_stream);
  return mrb_bool_value(!state || state->closed);
}

static mrb_value
mrb_zlib_stream_finished(mrb_state *mrb, mrb_value self)
{
  return mrb_bool_value(mrb_zlib_stream_get(mrb, self)->finished);
}

static mrb_value
mrb_zlib_stream_total_in(mrb_state *mrb, mrb_value self)
{
  return mrb_int_value(mrb, mrb_zlib_stream_get(mrb, self)->stream.total_in);
}

static mrb_value
mrb_zlib_stream_total_out(mrb_state *mrb, mrb_value self)
{
  return mrb_int_value(mrb, mrb_zlib_stream_get(mrb, self)->stream.total_out);
}

static mrb_value
mrb_zlib_stream_adler(mrb_state *mrb, mrb_value self)
{
  return mrb_int_value(mrb, mrb_zlib_stream_get(mrb, self)->stream.adler);
}

static mrb_value
mrb_zlib_stream_avail_in(mrb_state *mrb, mrb_value self)
{
  return mrb_int_value(mrb, mrb_zlib_stream_get(mrb, self)->stream.avail_in);
}

static mrb_value
mrb_zlib_stream_avail_out(mrb_state *mrb, mrb_value self)
{
  return mrb_int_value(mrb, mrb_zlib_stream_get(mrb, self)->output_capacity);
}

static mrb_value
mrb_zlib_stream_set_avail_out(mrb_state *mrb, mrb_value self)
{
  mrb_int capacity;
  mrb_get_args(mrb, "i", &capacity);
  if (capacity < 0 || (uint64_t)capacity > UINT32_MAX) mrb_raise(mrb, mrb_class_get(mrb, "RangeError"), "capacity out of range");
  mrb_zlib_stream_get(mrb, self)->output_capacity = (uInt)capacity;
  return mrb_int_value(mrb, capacity);
}

static mrb_value
mrb_zlib_stream_data_type(mrb_state *mrb, mrb_value self)
{
  return mrb_int_value(mrb, mrb_zlib_stream_get(mrb, self)->stream.data_type);
}

static mrb_value
mrb_zlib_stream_flush_next_out(mrb_state *mrb, mrb_value self)
{
  mrb_zlib_stream_get(mrb, self);
  mrb_value output = mrb_iv_get(mrb, self, mrb_intern_lit(mrb, "@buffered_output"));
  mrb_iv_set(mrb, self, mrb_intern_lit(mrb, "@buffered_output"), mrb_nil_value());
  return mrb_nil_p(output) ? mrb_str_new(mrb, NULL, 0) : output;
}

static mrb_value
mrb_zlib_stream_flush_next_in(mrb_state *mrb, mrb_value self)
{
  mrb_zlib_stream *state = mrb_zlib_stream_get(mrb, self);
  mrb_value input = mrb_str_new(mrb, (const char *)state->stream.next_in, state->stream.avail_in);
  state->stream.avail_in = 0;
  return input;
}

static mrb_value
mrb_zlib_stream_dictionary(mrb_state *mrb, mrb_value self)
{
  mrb_value dictionary;
  mrb_get_args(mrb, "S", &dictionary);
  mrb_zlib_stream *state = mrb_zlib_stream_get(mrb, self);
  int ret = state->compress ? deflateSetDictionary(&state->stream,
      (Bytef *)RSTRING_PTR(dictionary), (uInt)RSTRING_LEN(dictionary)) :
      inflateSetDictionary(&state->stream, (Bytef *)RSTRING_PTR(dictionary), (uInt)RSTRING_LEN(dictionary));
  if (ret != Z_OK) mrb_raise(mrb, mrb_zlib_error_class(mrb, ret), "dictionary rejected");
  return dictionary;
}

static mrb_value
mrb_zlib_stream_params(mrb_state *mrb, mrb_value self)
{
  mrb_int level, strategy;
  mrb_get_args(mrb, "ii", &level, &strategy);
  mrb_zlib_stream *state = mrb_zlib_stream_get(mrb, self);
  if (!state->output_capacity) mrb_raise(mrb, mrb_zlib_error_class(mrb, Z_STREAM_ERROR), "no output space for parameter change");
  unsigned char output[4096];
  state->stream.next_out = output;
  state->stream.avail_out = state->output_capacity < sizeof(output) ? state->output_capacity : sizeof(output);
  uInt capacity = state->stream.avail_out;
  int ret = deflateParams(&state->stream, (int)level, (int)strategy);
  size_t produced = capacity - state->stream.avail_out;
  state->output_capacity = state->stream.avail_out;
  state->stream.next_out = Z_NULL;
  state->stream.avail_out = 0;
  if (produced) {
    mrb_value buffered = mrb_iv_get(mrb, self, mrb_intern_lit(mrb, "@buffered_output"));
    if (mrb_nil_p(buffered)) buffered = mrb_str_new(mrb, NULL, 0);
    mrb_str_cat(mrb, buffered, (const char *)output, produced);
    mrb_iv_set(mrb, self, mrb_intern_lit(mrb, "@buffered_output"), buffered);
  }
  if (ret != Z_OK) mrb_raise(mrb, mrb_zlib_error_class(mrb, ret), "parameter change failed");
  return mrb_nil_value();
}

static mrb_value
mrb_zlib_stream_sync(mrb_state *mrb, mrb_value self)
{
  mrb_value input;
  mrb_get_args(mrb, "S", &input);
  mrb_zlib_stream *state = mrb_zlib_stream_get(mrb, self);
  state->stream.next_in = (Bytef *)RSTRING_PTR(input);
  state->stream.avail_in = (uInt)RSTRING_LEN(input);
  int ret = inflateSync(&state->stream);
  state->stream.next_in = Z_NULL;
  state->stream.avail_in = 0;
  if (ret != Z_OK && ret != Z_DATA_ERROR && ret != Z_BUF_ERROR) {
    mrb_raise(mrb, mrb_zlib_error_class(mrb, ret), "sync failed");
  }
  return mrb_bool_value(ret == Z_OK);
}

static mrb_value
mrb_zlib_stream_sync_point(mrb_state *mrb, mrb_value self)
{
  int ret = inflateSyncPoint(&mrb_zlib_stream_get(mrb, self)->stream);
  if (ret < 0) mrb_raise(mrb, mrb_zlib_error_class(mrb, ret), "sync point failed");
  return mrb_bool_value(ret == 1);
}

static mrb_value
mrb_zlib_crc_table(mrb_state *mrb, mrb_value self)
{
  const z_crc_t *table = get_crc_table();
  mrb_value result = mrb_ary_new_capa(mrb, 256);
  for (int index = 0; index < 256; index++) {
    mrb_ary_push(mrb, result, mrb_int_value(mrb, (mrb_int)table[index]));
  }
  return result;
}

static mrb_value
mrb_zlib_version(mrb_state *mrb, mrb_value self)
{
  return mrb_str_new_cstr(mrb, zlibVersion());
}

static mrb_value
mrb_zlib_crc32_combine(mrb_state *mrb, mrb_value self)
{
  mrb_int first, second, length;
  mrb_get_args(mrb, "iii", &first, &second, &length);
  return mrb_int_value(mrb, (mrb_int)crc32_combine((uLong)first, (uLong)second, (z_off_t)length));
}

static mrb_value
mrb_zlib_adler32_combine(mrb_state *mrb, mrb_value self)
{
  mrb_int first, second, length;
  mrb_get_args(mrb, "iii", &first, &second, &length);
  return mrb_int_value(mrb, (mrb_int)adler32_combine((uLong)first, (uLong)second, (z_off_t)length));
}

void
mrb_mruby_zlib_gem_init(mrb_state *mrb)
{
  struct RClass *zlib;

  zlib = mrb_define_module(mrb, "Zlib");
  struct RClass *error = mrb_define_class_under(mrb, zlib, "Error", mrb_class_get(mrb, "StandardError"));
  MRB_SET_INSTANCE_TT(error, MRB_TT_EXCEPTION);
  struct RClass *buffer_error = mrb_define_class_under(mrb, zlib, "BufError", error);
  struct RClass *data_error = mrb_define_class_under(mrb, zlib, "DataError", error);
  struct RClass *stream_error = mrb_define_class_under(mrb, zlib, "StreamError", error);
  struct RClass *need_dictionary = mrb_define_class_under(mrb, zlib, "NeedDict", error);
  MRB_SET_INSTANCE_TT(buffer_error, MRB_TT_EXCEPTION);
  MRB_SET_INSTANCE_TT(data_error, MRB_TT_EXCEPTION);
  MRB_SET_INSTANCE_TT(stream_error, MRB_TT_EXCEPTION);
  MRB_SET_INSTANCE_TT(need_dictionary, MRB_TT_EXCEPTION);
  mrb_define_module_function(mrb, zlib, "deflate", mrb_zlib_deflate, MRB_ARGS_REQ(1));
  mrb_define_module_function(mrb, zlib, "gzip", mrb_zlib_gzip, MRB_ARGS_REQ(1));
  mrb_define_module_function(mrb, zlib, "inflate", mrb_zlib_inflate, MRB_ARGS_REQ(1));
  mrb_define_module_function(mrb, zlib, "crc32", mrb_zlib_crc32, MRB_ARGS_ARG(1, 1));
  mrb_define_module_function(mrb, zlib, "adler32", mrb_zlib_adler32, MRB_ARGS_ARG(1, 1));
  mrb_define_module_function(mrb, zlib, "crc_table", mrb_zlib_crc_table, MRB_ARGS_NONE());
  mrb_define_module_function(mrb, zlib, "zlib_version", mrb_zlib_version, MRB_ARGS_NONE());
  mrb_define_module_function(mrb, zlib, "crc32_combine", mrb_zlib_crc32_combine, MRB_ARGS_REQ(3));
  mrb_define_module_function(mrb, zlib, "adler32_combine", mrb_zlib_adler32_combine, MRB_ARGS_REQ(3));
  struct RClass *stream = mrb_define_class_under(mrb, zlib, "ZStream", mrb->object_class);
  MRB_SET_INSTANCE_TT(stream, MRB_TT_DATA);
  mrb_define_method(mrb, stream, "finish", mrb_zlib_stream_finish, MRB_ARGS_NONE());
  mrb_define_method(mrb, stream, "reset", mrb_zlib_stream_reset, MRB_ARGS_NONE());
  mrb_define_method(mrb, stream, "close", mrb_zlib_stream_close, MRB_ARGS_NONE());
  mrb_define_method(mrb, stream, "end", mrb_zlib_stream_close, MRB_ARGS_NONE());
  mrb_define_method(mrb, stream, "closed?", mrb_zlib_stream_closed, MRB_ARGS_NONE());
  mrb_define_method(mrb, stream, "ended?", mrb_zlib_stream_closed, MRB_ARGS_NONE());
  mrb_define_method(mrb, stream, "finished?", mrb_zlib_stream_finished, MRB_ARGS_NONE());
  mrb_define_method(mrb, stream, "stream_end?", mrb_zlib_stream_finished, MRB_ARGS_NONE());
  mrb_define_method(mrb, stream, "avail_in", mrb_zlib_stream_avail_in, MRB_ARGS_NONE());
  mrb_define_method(mrb, stream, "avail_out", mrb_zlib_stream_avail_out, MRB_ARGS_NONE());
  mrb_define_method(mrb, stream, "avail_out=", mrb_zlib_stream_set_avail_out, MRB_ARGS_REQ(1));
  mrb_define_method(mrb, stream, "data_type", mrb_zlib_stream_data_type, MRB_ARGS_NONE());
  mrb_define_method(mrb, stream, "flush_next_in", mrb_zlib_stream_flush_next_in, MRB_ARGS_NONE());
  mrb_define_method(mrb, stream, "flush_next_out", mrb_zlib_stream_flush_next_out, MRB_ARGS_NONE());
  mrb_define_method(mrb, stream, "total_in", mrb_zlib_stream_total_in, MRB_ARGS_NONE());
  mrb_define_method(mrb, stream, "total_out", mrb_zlib_stream_total_out, MRB_ARGS_NONE());
  mrb_define_method(mrb, stream, "adler", mrb_zlib_stream_adler, MRB_ARGS_NONE());
  mrb_define_method(mrb, stream, "<<", mrb_zlib_stream_append, MRB_ARGS_REQ(1));
  struct RClass *deflater = mrb_define_class_under(mrb, zlib, "Deflate", stream);
  struct RClass *inflater = mrb_define_class_under(mrb, zlib, "Inflate", stream);
  MRB_SET_INSTANCE_TT(deflater, MRB_TT_DATA);
  MRB_SET_INSTANCE_TT(inflater, MRB_TT_DATA);
  mrb_define_method(mrb, deflater, "initialize", mrb_zlib_stream_initialize, MRB_ARGS_OPT(4));
  mrb_define_method(mrb, inflater, "initialize", mrb_zlib_stream_initialize, MRB_ARGS_OPT(1));
  mrb_define_method(mrb, deflater, "deflate", mrb_zlib_stream_deflate, MRB_ARGS_ARG(1, 1));
  mrb_define_method(mrb, inflater, "inflate", mrb_zlib_stream_inflate, MRB_ARGS_REQ(1));
  mrb_define_method(mrb, deflater, "set_dictionary", mrb_zlib_stream_dictionary, MRB_ARGS_REQ(1));
  mrb_define_method(mrb, deflater, "flush", mrb_zlib_stream_flush, MRB_ARGS_OPT(1));
  mrb_define_method(mrb, deflater, "params", mrb_zlib_stream_params, MRB_ARGS_REQ(2));
  mrb_define_method(mrb, inflater, "set_dictionary", mrb_zlib_stream_dictionary, MRB_ARGS_REQ(1));
  mrb_define_method(mrb, inflater, "sync", mrb_zlib_stream_sync, MRB_ARGS_REQ(1));
  mrb_define_method(mrb, inflater, "sync_point?", mrb_zlib_stream_sync_point, MRB_ARGS_NONE());
  mrb_define_const(mrb, zlib, "NO_FLUSH", mrb_int_value(mrb, Z_NO_FLUSH));
  mrb_define_const(mrb, zlib, "SYNC_FLUSH", mrb_int_value(mrb, Z_SYNC_FLUSH));
  mrb_define_const(mrb, zlib, "FULL_FLUSH", mrb_int_value(mrb, Z_FULL_FLUSH));
  mrb_define_const(mrb, zlib, "FINISH", mrb_int_value(mrb, Z_FINISH));
  mrb_define_class_method(mrb, deflater, "deflate", mrb_zlib_deflate, MRB_ARGS_ARG(1, 1));
  mrb_define_class_method(mrb, inflater, "inflate", mrb_zlib_inflate, MRB_ARGS_REQ(1));
  mrb_mruby_zlib_gzip_init(mrb);
}

void
mrb_mruby_zlib_gem_final(mrb_state *mrb)
{
}
