#include "gzip.h"
#include "mruby/hash.h"

#include <string.h>

static int
reader_encoding_mode(mrb_state *mrb, mrb_value encoding)
{
  mrb_value normalized = mrb_funcall(mrb, mrb_ensure_string_type(mrb, encoding), "upcase", 0);
  const char *name = mrb_str_to_cstr(mrb, normalized);
  if (strcmp(name, "UTF-8") == 0) return GZIP_UTF8;
  if (strcmp(name, "ASCII-8BIT") == 0 || strcmp(name, "US-ASCII") == 0) return GZIP_BYTES;
  if (strcmp(name, "UTF-16LE") == 0) return GZIP_UTF16LE;
  mrb_raise(mrb, mrb_class_get(mrb, "ArgumentError"), "unsupported gzip encoding");
}

static struct RClass *
reader_data_error_class(mrb_state *mrb)
{
  struct RClass *zlib = mrb_module_get(mrb, "Zlib");
  mrb_sym symbol = mrb_intern_lit(mrb, "DataError");

  if (mrb_const_defined_at(mrb, mrb_obj_value(zlib), symbol)) {
    return mrb_class_get_under(mrb, zlib, "DataError");
  }
  return mrb_class_get_under(mrb, zlib, "Error");
}

static mrb_value
reader_readpartial_body(mrb_state *mrb, void *pointer)
{
  mrb_value io = *(mrb_value *)pointer;
  return mrb_funcall(mrb, io, "readpartial", 1,
      mrb_int_value(mrb, MRB_GZIP_READ_SIZE));
}

static int
reader_raw_read(mrb_state *mrb, mrb_value self, mrb_gzip_state *gz)
{
  mrb_value io = mrb_gzip_io(mrb, self);
  mrb_value chunk;

  if (mrb_nil_p(io)) mrb_gzip_raise_closed(mrb);

  if (mrb_respond_to(mrb, io, mrb_intern_lit(mrb, "read"))) {
    chunk = mrb_funcall(mrb, io, "read", 1,
        mrb_int_value(mrb, MRB_GZIP_READ_SIZE));
  }
  else if (mrb_respond_to(mrb, io, mrb_intern_lit(mrb, "readpartial"))) {
    mrb_bool error = FALSE;
    mrb_value result = mrb_protect_error(mrb, reader_readpartial_body,
        &io, &error);
    if (error) {
      mrb->exc = NULL;
      if (mrb_obj_is_kind_of(mrb, result, mrb_class_get(mrb, "EOFError"))) {
        return 0;
      }
      mrb_exc_raise(mrb, result);
    }
    chunk = result;
  }
  else {
    chunk = mrb_funcall(mrb, io, "read", 1,
        mrb_int_value(mrb, MRB_GZIP_READ_SIZE));
  }

  if (mrb_nil_p(chunk)) return 0;
  chunk = mrb_ensure_string_type(mrb, chunk);
  if (RSTRING_LEN(chunk) == 0) return 0;
  mrb_gzip_in_append(mrb, gz, (const unsigned char *)RSTRING_PTR(chunk),
      (size_t)RSTRING_LEN(chunk));
  if (gz->header_written) {
    gz->bytes_read_since_header += (uint64_t)RSTRING_LEN(chunk);
  }
  return 1;
}

static int
reader_fill_input(mrb_state *mrb, mrb_value self, mrb_gzip_state *gz,
    size_t minimum)
{
  while (gz->in_len < minimum) {
    if (!reader_raw_read(mrb, self, gz)) return 0;
  }
  return 1;
}

static size_t
reader_find_zero(mrb_state *mrb, mrb_value self, mrb_gzip_state *gz)
{
  for (;;) {
    size_t index;
    for (index = 0; index < gz->in_len; index++) {
      if (gz->in_buf[index] == 0) return index;
    }
    if (!reader_raw_read(mrb, self, gz)) {
      mrb_gzip_raise(mrb, mrb_gzip_error_class, "unexpected end of file");
    }
  }
}

static void
reader_read_header(mrb_state *mrb, mrb_value self, mrb_gzip_state *gz)
{
  unsigned char flags;
  uint32_t mtime;

  if (!reader_fill_input(mrb, self, gz, 10)) {
    mrb_gzip_raise(mrb, mrb_gzip_error_class, "not in gzip format");
  }
  if (gz->in_buf[0] != 0x1f || gz->in_buf[1] != 0x8b) {
    mrb_gzip_raise(mrb, mrb_gzip_error_class, "not in gzip format");
  }
  if (gz->in_buf[2] != 8) {
    mrb_gzip_raisef(mrb, mrb_gzip_error_class,
        "unsupported compression method %d", (int)gz->in_buf[2]);
  }

  flags = gz->in_buf[3];
  if (flags & MRB_GZIP_FLAG_MULTIPART) {
    mrb_gzip_raise(mrb, mrb_gzip_error_class,
        "multi-part gzip file is not supported");
  }
  else if (flags & MRB_GZIP_FLAG_ENCRYPT) {
    mrb_gzip_raise(mrb, mrb_gzip_error_class,
        "encrypted gzip file is not supported");
  }
  else if (flags & MRB_GZIP_FLAG_UNKNOWN) {
    mrb_gzip_raisef(mrb, mrb_gzip_error_class,
        "unknown flags 0x%02x", (unsigned int)flags);
  }

  if (gz->in_buf[8] & MRB_GZIP_EXTRA_FAST) {
    gz->level = Z_BEST_SPEED;
  }
  else if (gz->in_buf[8] & MRB_GZIP_EXTRA_SLOW) {
    gz->level = Z_BEST_COMPRESSION;
  }
  else {
    gz->level = Z_DEFAULT_COMPRESSION;
  }

  mtime = mrb_gzip_get32(&gz->in_buf[4]);
  gz->mtime = (int64_t)mtime;
  gz->os_code = gz->in_buf[9];
  mrb_gzip_in_discard(gz, 10);

  if (flags & MRB_GZIP_FLAG_EXTRA) {
    uint16_t extra_length;
    if (!reader_fill_input(mrb, self, gz, 2)) {
      mrb_gzip_raise(mrb, mrb_gzip_error_class, "unexpected end of file");
    }
    extra_length = mrb_gzip_get16(gz->in_buf);
    if (!reader_fill_input(mrb, self, gz, (size_t)extra_length + 2)) {
      mrb_gzip_raise(mrb, mrb_gzip_error_class, "unexpected end of file");
    }
    mrb_gzip_in_discard(gz, (size_t)extra_length + 2);
  }
  if (flags & MRB_GZIP_FLAG_ORIG_NAME) {
    size_t length = reader_find_zero(mrb, self, gz);
    mrb_iv_set(mrb, self, mrb_intern_lit(mrb, "@orig_name"),
        mrb_str_new(mrb, (const char *)gz->in_buf, (mrb_int)length));
    mrb_gzip_in_discard(gz, length + 1);
  }
  if (flags & MRB_GZIP_FLAG_COMMENT) {
    size_t length = reader_find_zero(mrb, self, gz);
    mrb_iv_set(mrb, self, mrb_intern_lit(mrb, "@comment"),
        mrb_str_new(mrb, (const char *)gz->in_buf, (mrb_int)length));
    mrb_gzip_in_discard(gz, length + 1);
  }

  gz->header_written = 1;
  gz->bytes_read_since_header = (uint64_t)gz->in_len;
}

static void
reader_check_footer(mrb_state *mrb, mrb_value self, mrb_gzip_state *gz)
{
  uint32_t crc;
  uint32_t length;

  if (!gz->finished || gz->out_len > 0 || gz->footer_checked) return;
  if (!reader_fill_input(mrb, self, gz, 8)) {
    mrb_gzip_raise(mrb, mrb_gzip_nofooter_class, "footer is not found");
  }

  crc = mrb_gzip_get32(gz->in_buf);
  length = mrb_gzip_get32(gz->in_buf + 4);
  mrb_gzip_in_discard(gz, 8);
  gz->footer_checked = 1;

  if (gz->crc != crc) {
    mrb_gzip_raise(mrb, mrb_gzip_crc_error_class,
        "invalid compressed data -- crc error");
  }
  if ((uint32_t)gz->produced_total != length) {
    mrb_gzip_raise(mrb, mrb_gzip_length_error_class,
        "invalid compressed data -- length error");
  }
}

static int
reader_pump(mrb_state *mrb, mrb_value self, mrb_gzip_state *gz)
{
  if (gz->finished) return 0;

  for (;;) {
    uInt available_in;
    uInt available_out;
    size_t consumed;
    size_t produced;
    int result;

    if (gz->in_len == 0) {
      if (!reader_raw_read(mrb, self, gz)) {
        mrb_gzip_raise(mrb, mrb_gzip_error_class, "unexpected end of file");
      }
    }

    mrb_gzip_out_reserve(mrb, gz, gz->out_len + MRB_GZIP_OUT_SIZE);
    available_in = gz->in_len > (size_t)UINT32_MAX
        ? UINT32_MAX : (uInt)gz->in_len;
    available_out = (gz->out_capa - gz->out_len) > (size_t)UINT32_MAX
        ? UINT32_MAX : (uInt)(gz->out_capa - gz->out_len);

    gz->stream.next_in = gz->in_buf;
    gz->stream.avail_in = available_in;
    gz->stream.next_out = gz->out_buf + gz->out_len;
    gz->stream.avail_out = available_out;

    result = inflate(&gz->stream, Z_NO_FLUSH);
    consumed = (size_t)(available_in - gz->stream.avail_in);
    produced = (size_t)(available_out - gz->stream.avail_out);

    if (consumed > 0) {
      mrb_gzip_in_discard(gz, consumed);
    }
    gz->out_len += produced;
    gz->produced_total += produced;

    if (result == Z_STREAM_END) {
      gz->finished = 1;
      return produced > 0;
    }
    if (result == Z_OK) {
      if (produced > 0) return 1;
      if (consumed > 0) continue;
      if (gz->in_len == 0) continue;
      return 0;
    }
    if (result == Z_BUF_ERROR) {
      if (gz->in_len == 0) continue;
      if (gz->out_len == gz->out_capa) return 0;
      mrb_gzip_raise_zlib(mrb, gz, result);
    }
    mrb_gzip_raise_zlib(mrb, gz, result);
  }
}

static void
reader_account_consumed(mrb_state *mrb, mrb_gzip_state *gz, size_t length)
{
  if ((mrb_int)length <= gz->ungetc_skip) {
    gz->ungetc_skip -= (mrb_int)length;
  }
  else {
    size_t skip = (size_t)gz->ungetc_skip;
    mrb_gzip_update_crc(mrb, gz, gz->out_buf + skip, length - skip);
    gz->ungetc_skip = 0;
  }
}

static void
reader_drop(mrb_gzip_state *gz, size_t length)
{
  if (length < gz->out_len) {
    memmove(gz->out_buf, gz->out_buf + length, gz->out_len - length);
  }
  gz->out_len -= length;
}

static mrb_value
reader_consume(mrb_state *mrb, mrb_gzip_state *gz, size_t length)
{
  mrb_value string = mrb_str_new(mrb, (const char *)gz->out_buf,
      (mrb_int)length);

  reader_account_consumed(mrb, gz, length);
  reader_drop(gz, length);
  return string;
}

static void
reader_ensure(mrb_state *mrb, mrb_value self, mrb_gzip_state *gz, size_t need)
{
  while (gz->out_len < need && !gz->finished) {
    if (!reader_pump(mrb, self, gz)) {
      if (gz->out_len == 0 && !gz->finished) {
        mrb_raise(mrb, reader_data_error_class(mrb),
            "inflate made no progress");
      }
      break;
    }
  }
}

static size_t
reader_find_separator(mrb_state *mrb, mrb_value self, mrb_gzip_state *gz,
    const unsigned char *separator, size_t separator_length, size_t *position)
{
  size_t search = 0;

  for (;;) {
    if (gz->out_len >= separator_length) {
      size_t index;
      size_t limit = gz->out_len - separator_length;
      for (index = search; index <= limit; index++) {
        if (memcmp(gz->out_buf + index, separator, separator_length) == 0) {
          *position = index;
          return 1;
        }
      }
      search = gz->out_len >= separator_length - 1
          ? gz->out_len - separator_length + 1 : 0;
    }
    if (gz->finished) return 0;
    if (!reader_pump(mrb, self, gz)) {
      if (gz->finished) return 0;
      if (gz->out_len == 0) {
        mrb_raise(mrb, reader_data_error_class(mrb),
            "inflate made no progress");
      }
    }
  }
}

static void
reader_skip_newlines(mrb_state *mrb, mrb_value self, mrb_gzip_state *gz)
{
  for (;;) {
    while (gz->out_len > 0 && gz->out_buf[0] == '\n') {
      reader_consume(mrb, gz, 1);
    }
    if (gz->out_len > 0 || gz->finished) return;
    if (!reader_pump(mrb, self, gz)) {
      if (gz->finished) return;
      mrb_raise(mrb, reader_data_error_class(mrb),
          "inflate made no progress");
    }
  }
}

static mrb_value
reader_read_all(mrb_state *mrb, mrb_value self, mrb_gzip_state *gz)
{
  mrb_value result = mrb_str_new(mrb, NULL, 0);
  mrb_gc_protect(mrb, result);

  for (;;) {
    if (gz->out_len > 0) {
      size_t length = gz->out_len;
      reader_account_consumed(mrb, gz, length);
      mrb_str_cat(mrb, result, (const char *)gz->out_buf, (mrb_int)length);
      reader_drop(gz, length);
    }
    if (gz->finished) break;
    if (!reader_pump(mrb, self, gz)) {
      if (!gz->finished) {
        mrb_gzip_raise(mrb, mrb_gzip_error_class, "unexpected end of file");
      }
    }
  }
  return result;
}

static mrb_value
reader_gets_value(mrb_state *mrb, mrb_value self, mrb_gzip_state *gz,
    mrb_value separator_value)
{
  if (mrb_nil_p(separator_value)) {
    mrb_value result = reader_read_all(mrb, self, gz);
    if (RSTRING_LEN(result) == 0) return mrb_nil_value();
    gz->lineno++;
    return result;
  }

  {
    mrb_value separator_string = mrb_ensure_string_type(mrb, separator_value);
    const unsigned char *separator;
    size_t separator_length;

    mrb_gc_protect(mrb, separator_string);
    separator = (const unsigned char *)RSTRING_PTR(separator_string);
    separator_length = (size_t)RSTRING_LEN(separator_string);

    if (separator_length == 0) {
      static const unsigned char paragraph[] = {'\n', '\n'};
      size_t position;

      reader_skip_newlines(mrb, self, gz);
      if (gz->out_len == 0 && gz->finished) {
        reader_check_footer(mrb, self, gz);
        return mrb_nil_value();
      }
      if (!reader_find_separator(mrb, self, gz, paragraph, 2, &position)) {
        if (gz->out_len == 0) {
          reader_check_footer(mrb, self, gz);
          return mrb_nil_value();
        }
        {
          mrb_value result = reader_consume(mrb, gz, gz->out_len);
          gz->lineno++;
          return result;
        }
      }
      {
        mrb_value result = reader_consume(mrb, gz, position + 2);
        gz->lineno++;
        reader_skip_newlines(mrb, self, gz);
        return result;
      }
    }

    {
      size_t position;
      if (!reader_find_separator(mrb, self, gz, separator, separator_length,
            &position)) {
        if (gz->out_len == 0) {
          reader_check_footer(mrb, self, gz);
          return mrb_nil_value();
        }
        {
          mrb_value result = reader_consume(mrb, gz, gz->out_len);
          gz->lineno++;
          return result;
        }
      }
      {
        mrb_value result = reader_consume(mrb, gz,
            position + separator_length);
        gz->lineno++;
        return result;
      }
    }
  }
}

static mrb_value
reader_to_enum(mrb_state *mrb, mrb_value self, const char *name,
    int has_argument, mrb_value argument)
{
  mrb_value arguments[2];
  mrb_int count = 1;

  arguments[0] = mrb_symbol_value(mrb_intern_cstr(mrb, name));
  if (has_argument) {
    arguments[1] = argument;
    count = 2;
  }
  return mrb_funcall_argv(mrb, self, mrb_intern_lit(mrb, "to_enum"),
      count, arguments);
}

static mrb_value
reader_initialize(mrb_state *mrb, mrb_value self)
{
  mrb_value io;
  mrb_value options = mrb_nil_value();
  int encoding_mode = GZIP_UTF8;
  mrb_gzip_state *gz;
  int result;

  mrb_get_args(mrb, "o|H", &io, &options);
  if (!mrb_nil_p(options)) {
    mrb_value encoding = mrb_hash_get(mrb, options, mrb_symbol_value(mrb_intern_lit(mrb, "external_encoding")));
    if (mrb_nil_p(encoding)) encoding = mrb_hash_get(mrb, options, mrb_symbol_value(mrb_intern_lit(mrb, "encoding")));
    if (!mrb_nil_p(encoding)) {
      mrb_value parts = mrb_funcall(mrb, mrb_ensure_string_type(mrb, encoding), "split", 1, mrb_str_new_lit(mrb, ":"));
      if (RARRAY_LEN(parts) == 0) mrb_raise(mrb, mrb_class_get(mrb, "ArgumentError"), "unsupported gzip encoding");
      encoding_mode = reader_encoding_mode(mrb, mrb_ary_ref(mrb, parts, 0));
      if (RARRAY_LEN(parts) > 1) encoding_mode = reader_encoding_mode(mrb, mrb_ary_ref(mrb, parts, 1));
    }
    mrb_value internal = mrb_hash_get(mrb, options, mrb_symbol_value(mrb_intern_lit(mrb, "internal_encoding")));
    if (!mrb_nil_p(internal)) encoding_mode = reader_encoding_mode(mrb, internal);
  }
  gz = mrb_gzip_state_new(mrb, self, 0);
  gz->encoding_mode = encoding_mode;
  result = inflateInit2(&gz->stream, MRB_GZIP_WINDOW_BITS);
  if (result != Z_OK) {
    mrb_gzip_raise_zlib(mrb, gz, result);
  }
  gz->stream_initialized = 1;
  mrb_iv_set(mrb, self, mrb_intern_lit(mrb, "@io"), io);
  mrb_gzip_define_path(mrb, self, io);
  reader_read_header(mrb, self, gz);
  return self;
}

static mrb_value
reader_rewind(mrb_state *mrb, mrb_value self)
{
  mrb_gzip_state *gz = mrb_gzip_get(mrb, self);
  mrb_value io = mrb_gzip_io(mrb, self);
  uint64_t consumed;
  int result;

  if (mrb_nil_p(io)) mrb_gzip_raise_closed(mrb);
  consumed = gz->bytes_read_since_header;

  if (consumed > 0) {
    mrb_funcall(mrb, io, "seek", 2,
        mrb_int_value(mrb, -(mrb_int)consumed),
        mrb_int_value(mrb, 1));
  }
  result = inflateReset(&gz->stream);
  if (result != Z_OK) {
    mrb_gzip_raise_zlib(mrb, gz, result);
  }

  gz->in_len = 0;
  gz->out_len = 0;
  gz->produced_total = 0;
  gz->crc = (uint32_t)crc32(0L, Z_NULL, 0);
  gz->lineno = 0;
  gz->ungetc_skip = 0;
  gz->finished = 0;
  gz->footer_checked = 0;
  gz->bytes_read_since_header = 0;
  return mrb_int_value(mrb, 0);
}

static mrb_value
reader_unused(mrb_state *mrb, mrb_value self)
{
  mrb_gzip_state *gz =
      DATA_GET_PTR(mrb, self, &mrb_gzip_data_type, mrb_gzip_state);

  if (!gz || gz->ended) return mrb_nil_value();
  if (!gz->finished || gz->out_len > 0) return mrb_nil_value();
  reader_check_footer(mrb, self, gz);
  if (gz->in_len == 0) return mrb_nil_value();
  return mrb_str_new(mrb, (const char *)gz->in_buf, (mrb_int)gz->in_len);
}

static mrb_value
reader_read(mrb_state *mrb, mrb_value self)
{
  mrb_value length_value = mrb_nil_value();
  mrb_gzip_state *gz = mrb_gzip_get(mrb, self);
  mrb_int arguments = mrb_get_args(mrb, "|o", &length_value);
  mrb_int length;

  if (arguments == 0 || mrb_nil_p(length_value)) {
    return reader_read_all(mrb, self, gz);
  }
  length = mrb_gzip_to_int(mrb, length_value);
  if (length < 0) {
    mrb_gzip_raise_negative_length(mrb, length);
  }
  if (length == 0) {
    return mrb_str_new(mrb, NULL, 0);
  }

  reader_ensure(mrb, self, gz, (size_t)length);
  if (gz->out_len > 0) {
    size_t take = gz->out_len < (size_t)length
        ? gz->out_len : (size_t)length;
    return reader_consume(mrb, gz, take);
  }
  if (gz->finished) {
    reader_check_footer(mrb, self, gz);
  }
  return mrb_nil_value();
}

static mrb_value
reader_readpartial(mrb_state *mrb, mrb_value self)
{
  mrb_value length_value;
  mrb_value output = mrb_nil_value();
  mrb_gzip_state *gz = mrb_gzip_get(mrb, self);
  mrb_int length;
  mrb_value result;

  mrb_get_args(mrb, "o|o", &length_value, &output);
  length = mrb_gzip_to_int(mrb, length_value);
  if (length < 0) {
    mrb_gzip_raise_negative_length(mrb, length);
  }
  if (!mrb_nil_p(output) && !mrb_string_p(output)) {
    mrb_raise(mrb, mrb_class_get(mrb, "TypeError"),
        "no implicit conversion into String");
  }
  if (length == 0) {
    if (mrb_nil_p(output)) return mrb_str_new(mrb, NULL, 0);
    mrb_str_resize(mrb, output, 0);
    return output;
  }

  while (gz->out_len == 0 && !gz->finished) {
    if (!reader_pump(mrb, self, gz)) {
      if (!gz->finished && gz->out_len == 0) {
        mrb_raise(mrb, reader_data_error_class(mrb),
            "inflate made no progress");
      }
    }
  }
  if (gz->out_len == 0) {
    reader_check_footer(mrb, self, gz);
    if (!mrb_nil_p(output)) {
      mrb_str_resize(mrb, output, 0);
    }
    mrb_raise(mrb, mrb_class_get(mrb, "EOFError"), "end of file reached");
  }

  {
    size_t take = gz->out_len < (size_t)length
        ? gz->out_len : (size_t)length;
    result = reader_consume(mrb, gz, take);
  }
  if (!mrb_nil_p(output)) {
    mrb_str_resize(mrb, output, RSTRING_LEN(result));
    memcpy(RSTRING_PTR(output), RSTRING_PTR(result),
        (size_t)RSTRING_LEN(result));
    return output;
  }
  return result;
}

static size_t
reader_utf8_length(const unsigned char *data, size_t available)
{
  unsigned char first = data[0];
  size_t length = 1;

  if (first >= 0xc2 && first <= 0xdf) length = 2;
  else if (first >= 0xe0 && first <= 0xef) length = 3;
  else if (first >= 0xf0 && first <= 0xf4) length = 4;
  if (length > available) return available;
  return length;
}

static size_t
reader_utf8_character(const unsigned char *data, size_t available)
{
  size_t length = reader_utf8_length(data, available);
  size_t index;

  if (length <= 1) return 1;
  if (length > available) return available;
  for (index = 1; index < length; index++) {
    if ((data[index] & 0xc0) != 0x80) return 1;
  }
  return length;
}

static mrb_value
reader_getc(mrb_state *mrb, mrb_value self)
{
  mrb_gzip_state *gz = mrb_gzip_get(mrb, self);

  while (gz->out_len == 0 && !gz->finished) {
    if (!reader_pump(mrb, self, gz)) {
      if (!gz->finished && gz->out_len == 0) {
        mrb_raise(mrb, reader_data_error_class(mrb),
            "inflate made no progress");
      }
    }
  }
  if (gz->out_len == 0) {
    reader_check_footer(mrb, self, gz);
    return mrb_nil_value();
  }

  {
    if (gz->encoding_mode == GZIP_BYTES) return reader_consume(mrb, gz, 1);
    if (gz->encoding_mode == GZIP_UTF16LE) {
      while (gz->out_len < 2 && !gz->finished) {
        if (!reader_pump(mrb, self, gz)) break;
      }
      size_t needed = 2;
      if (gz->out_len >= 2 && gz->out_buf[1] >= 0xd8 && gz->out_buf[1] <= 0xdb) {
        while (gz->out_len < 4 && !gz->finished) {
          if (!reader_pump(mrb, self, gz)) break;
        }
        if (gz->out_len >= 4 && gz->out_buf[3] >= 0xdc && gz->out_buf[3] <= 0xdf) needed = 4;
      }
      return reader_consume(mrb, gz, gz->out_len < needed ? gz->out_len : needed);
    }
    size_t needed = reader_utf8_length(gz->out_buf, gz->out_len);
    while (gz->out_len < needed && !gz->finished) {
      if (!reader_pump(mrb, self, gz)) break;
    }
    needed = reader_utf8_character(gz->out_buf, gz->out_len);
    return reader_consume(mrb, gz, needed);
  }
}

static mrb_value
reader_getbyte(mrb_state *mrb, mrb_value self)
{
  mrb_gzip_state *gz = mrb_gzip_get(mrb, self);
  unsigned char byte;

  while (gz->out_len == 0 && !gz->finished) {
    if (!reader_pump(mrb, self, gz)) {
      if (!gz->finished && gz->out_len == 0) {
        mrb_raise(mrb, reader_data_error_class(mrb),
            "inflate made no progress");
      }
    }
  }
  if (gz->out_len == 0) {
    reader_check_footer(mrb, self, gz);
    return mrb_nil_value();
  }
  byte = gz->out_buf[0];
  reader_account_consumed(mrb, gz, 1);
  reader_drop(gz, 1);
  return mrb_int_value(mrb, (mrb_int)byte);
}

static mrb_value
reader_readchar(mrb_state *mrb, mrb_value self)
{
  mrb_value value = reader_getc(mrb, self);
  if (mrb_nil_p(value)) {
    mrb_raise(mrb, mrb_class_get(mrb, "EOFError"), "end of file reached");
  }
  return value;
}

static mrb_value
reader_readbyte(mrb_state *mrb, mrb_value self)
{
  mrb_value value = reader_getbyte(mrb, self);
  if (mrb_nil_p(value)) {
    mrb_raise(mrb, mrb_class_get(mrb, "EOFError"), "end of file reached");
  }
  return value;
}

static void
reader_unget(mrb_state *mrb, mrb_gzip_state *gz,
    const unsigned char *data, size_t length)
{
  if (length == 0) return;
  mrb_gzip_out_reserve(mrb, gz, gz->out_len + length);
  memmove(gz->out_buf + length, gz->out_buf, gz->out_len);
  memcpy(gz->out_buf, data, length);
  gz->out_len += length;
  gz->ungetc_skip += (mrb_int)length;
}

static mrb_value
reader_ungetc(mrb_state *mrb, mrb_value self)
{
  mrb_value value;
  mrb_gzip_state *gz;

  mrb_get_args(mrb, "o", &value);
  gz = mrb_gzip_get(mrb, self);
  if (mrb_integer_p(value)) {
    unsigned char byte = (unsigned char)mrb_integer(value);
    reader_unget(mrb, gz, &byte, 1);
  }
  else {
    mrb_value string = mrb_ensure_string_type(mrb, value);
    reader_unget(mrb, gz, (const unsigned char *)RSTRING_PTR(string),
        (size_t)RSTRING_LEN(string));
  }
  return mrb_nil_value();
}

static mrb_value
reader_ungetbyte(mrb_state *mrb, mrb_value self)
{
  mrb_value value;
  mrb_gzip_state *gz;
  unsigned char byte;

  mrb_get_args(mrb, "o", &value);
  gz = mrb_gzip_get(mrb, self);
  byte = mrb_gzip_to_char(mrb, value);
  reader_unget(mrb, gz, &byte, 1);
  return mrb_nil_value();
}

static mrb_value
reader_gets(mrb_state *mrb, mrb_value self)
{
  mrb_value separator = mrb_nil_value();
  mrb_gzip_state *gz = mrb_gzip_get(mrb, self);
  mrb_int arguments = mrb_get_args(mrb, "|o", &separator);

  if (arguments == 0) {
    separator = mrb_str_new_lit(mrb, "\n");
    mrb_gc_protect(mrb, separator);
  }
  return reader_gets_value(mrb, self, gz, separator);
}

static mrb_value
reader_readline(mrb_state *mrb, mrb_value self)
{
  mrb_value separator = mrb_nil_value();
  mrb_gzip_state *gz = mrb_gzip_get(mrb, self);
  mrb_value result;
  mrb_int arguments = mrb_get_args(mrb, "|o", &separator);

  if (arguments == 0) {
    separator = mrb_str_new_lit(mrb, "\n");
    mrb_gc_protect(mrb, separator);
  }
  result = reader_gets_value(mrb, self, gz, separator);
  if (mrb_nil_p(result)) {
    mrb_raise(mrb, mrb_class_get(mrb, "EOFError"), "end of file reached");
  }
  return result;
}

static mrb_value
reader_each(mrb_state *mrb, mrb_value self)
{
  mrb_value separator = mrb_nil_value();
  mrb_value block = mrb_nil_value();
  mrb_gzip_state *gz = mrb_gzip_get(mrb, self);
  mrb_int arguments = mrb_get_args(mrb, "|o&", &separator, &block);

  if (arguments == 0) {
    separator = mrb_str_new_lit(mrb, "\n");
    mrb_gc_protect(mrb, separator);
  }
  if (mrb_nil_p(block)) {
    return reader_to_enum(mrb, self, "each_line", arguments == 1, separator);
  }
  for (;;) {
    mrb_value line = reader_gets_value(mrb, self, gz, separator);
    if (mrb_nil_p(line)) break;
    mrb_yield(mrb, block, line);
  }
  return self;
}

static mrb_value
reader_readlines(mrb_state *mrb, mrb_value self)
{
  mrb_value separator = mrb_nil_value();
  mrb_value result = mrb_ary_new(mrb);
  mrb_gzip_state *gz = mrb_gzip_get(mrb, self);
  mrb_int arguments = mrb_get_args(mrb, "|o", &separator);

  if (arguments == 0) {
    separator = mrb_str_new_lit(mrb, "\n");
    mrb_gc_protect(mrb, separator);
  }
  for (;;) {
    mrb_value line = reader_gets_value(mrb, self, gz, separator);
    if (mrb_nil_p(line)) break;
    mrb_ary_push(mrb, result, line);
  }
  return result;
}

static mrb_value
reader_each_byte(mrb_state *mrb, mrb_value self)
{
  mrb_value block = mrb_nil_value();

  mrb_gzip_get(mrb, self);
  if (mrb_block_given_p(mrb)) {
    mrb_get_args(mrb, "&", &block);
  }
  if (mrb_nil_p(block)) {
    return reader_to_enum(mrb, self, "each_byte", 0, mrb_nil_value());
  }
  for (;;) {
    mrb_value byte = reader_getbyte(mrb, self);
    if (mrb_nil_p(byte)) break;
    mrb_yield(mrb, block, byte);
  }
  return mrb_nil_value();
}

static mrb_value
reader_each_char(mrb_state *mrb, mrb_value self)
{
  mrb_value block = mrb_nil_value();

  mrb_gzip_get(mrb, self);
  if (mrb_block_given_p(mrb)) {
    mrb_get_args(mrb, "&", &block);
  }
  if (mrb_nil_p(block)) {
    return reader_to_enum(mrb, self, "each_char", 0, mrb_nil_value());
  }
  for (;;) {
    mrb_value character = reader_getc(mrb, self);
    if (mrb_nil_p(character)) break;
    mrb_yield(mrb, block, character);
  }
  return mrb_nil_value();
}

static mrb_value
reader_eof(mrb_state *mrb, mrb_value self)
{
  mrb_gzip_state *gz = mrb_gzip_get(mrb, self);
  return mrb_bool_value(gz->finished && gz->out_len == 0);
}

static mrb_value
reader_pos(mrb_state *mrb, mrb_value self)
{
  mrb_gzip_state *gz = mrb_gzip_get(mrb, self);
  return mrb_int_value(mrb, (mrb_int)(uint32_t)(gz->produced_total - gz->out_len));
}

static mrb_value
reader_lineno(mrb_state *mrb, mrb_value self)
{
  mrb_gzip_state *gz = mrb_gzip_get(mrb, self);
  return mrb_int_value(mrb, gz->lineno);
}

static mrb_value
reader_set_lineno(mrb_state *mrb, mrb_value self)
{
  mrb_value value;
  mrb_gzip_state *gz;

  mrb_get_args(mrb, "o", &value);
  gz = mrb_gzip_get(mrb, self);
  gz->lineno = mrb_gzip_to_int(mrb, value);
  return value;
}

typedef struct {
  mrb_value self;
  mrb_gzip_state *gz;
} reader_footer_args;

static mrb_value
reader_footer_body(mrb_state *mrb, void *pointer)
{
  reader_footer_args *args = (reader_footer_args *)pointer;
  reader_check_footer(mrb, args->self, args->gz);
  return mrb_nil_value();
}

mrb_value
mrb_gzip_reader_finish(mrb_state *mrb, mrb_value self, mrb_gzip_state *gz,
    int close_io)
{
  mrb_value io = mrb_gzip_io(mrb, self);
  mrb_bool footer_error = FALSE;
  mrb_value footer_exception = mrb_nil_value();
  int result;

  if (mrb_nil_p(io)) mrb_gzip_raise_closed(mrb);
  mrb_gc_protect(mrb, io);

  if (gz->finished && gz->out_len == 0 && !gz->footer_checked) {
    reader_footer_args args;
    args.self = self;
    args.gz = gz;
    footer_exception = mrb_protect_error(mrb, reader_footer_body,
        &args, &footer_error);
    if (footer_error) {
      mrb->exc = NULL;
      mrb_gc_protect(mrb, footer_exception);
    }
  }

  result = inflateEnd(&gz->stream);
  gz->stream_initialized = 0;
  gz->ended = 1;

  if (footer_error) {
    mrb_exc_raise(mrb, footer_exception);
  }
  if (result != Z_OK) {
    mrb_gzip_raise_zlib(mrb, gz, result);
  }

  mrb_iv_set(mrb, self, mrb_intern_lit(mrb, "@io"), mrb_nil_value());
  mrb_iv_set(mrb, self, mrb_intern_lit(mrb, "@orig_name"), mrb_nil_value());
  mrb_iv_set(mrb, self, mrb_intern_lit(mrb, "@comment"), mrb_nil_value());

  if (close_io &&
      mrb_respond_to(mrb, io, mrb_intern_lit(mrb, "close"))) {
    mrb_funcall(mrb, io, "close", 0);
  }
  return io;
}

static mrb_value
reader_s_open(mrb_state *mrb, mrb_value self)
{
  mrb_value filename;
  mrb_value block = mrb_nil_value();
  mrb_value options = mrb_nil_value();
  mrb_value argv[2];

  mrb_int argc = mrb_get_args(mrb, "o|H&", &filename, &options, &block);
  argv[0] = filename;
  argv[1] = options;
  return mrb_gzip_open(mrb, self, "rb", argc, argv, block);
}

void
mrb_gzip_define_reader(mrb_state *mrb)
{
  struct RClass *reader = mrb_gzip_reader_class;

  mrb_define_class_method(mrb, reader, "open", reader_s_open,
      MRB_ARGS_ARG(1, 1));
  mrb_define_method(mrb, reader, "initialize", reader_initialize,
      MRB_ARGS_ARG(1, 1));
  mrb_define_method(mrb, reader, "rewind", reader_rewind, MRB_ARGS_NONE());
  mrb_define_method(mrb, reader, "unused", reader_unused, MRB_ARGS_NONE());
  mrb_define_method(mrb, reader, "read", reader_read, MRB_ARGS_OPT(1));
  mrb_define_method(mrb, reader, "readpartial", reader_readpartial,
      MRB_ARGS_ARG(1, 1));
  mrb_define_method(mrb, reader, "getc", reader_getc, MRB_ARGS_NONE());
  mrb_define_method(mrb, reader, "getbyte", reader_getbyte, MRB_ARGS_NONE());
  mrb_define_method(mrb, reader, "readchar", reader_readchar,
      MRB_ARGS_NONE());
  mrb_define_method(mrb, reader, "readbyte", reader_readbyte,
      MRB_ARGS_NONE());
  mrb_define_method(mrb, reader, "each_byte", reader_each_byte,
      MRB_ARGS_NONE());
  mrb_define_method(mrb, reader, "bytes", reader_each_byte,
      MRB_ARGS_NONE());
  mrb_define_method(mrb, reader, "each_char", reader_each_char,
      MRB_ARGS_NONE());
  mrb_define_method(mrb, reader, "ungetc", reader_ungetc, MRB_ARGS_REQ(1));
  mrb_define_method(mrb, reader, "ungetbyte", reader_ungetbyte,
      MRB_ARGS_REQ(1));
  mrb_define_method(mrb, reader, "gets", reader_gets, MRB_ARGS_OPT(1));
  mrb_define_method(mrb, reader, "readline", reader_readline,
      MRB_ARGS_OPT(1));
  mrb_define_method(mrb, reader, "each", reader_each, MRB_ARGS_OPT(1));
  mrb_define_method(mrb, reader, "each_line", reader_each,
      MRB_ARGS_OPT(1));
  mrb_define_method(mrb, reader, "lines", reader_each, MRB_ARGS_OPT(1));
  mrb_define_method(mrb, reader, "readlines", reader_readlines,
      MRB_ARGS_OPT(1));
  mrb_define_method(mrb, reader, "eof", reader_eof, MRB_ARGS_NONE());
  mrb_define_method(mrb, reader, "eof?", reader_eof, MRB_ARGS_NONE());
  mrb_define_method(mrb, reader, "pos", reader_pos, MRB_ARGS_NONE());
  mrb_define_method(mrb, reader, "tell", reader_pos, MRB_ARGS_NONE());
  mrb_define_method(mrb, reader, "lineno", reader_lineno, MRB_ARGS_NONE());
  mrb_define_method(mrb, reader, "lineno=", reader_set_lineno,
      MRB_ARGS_REQ(1));
}
