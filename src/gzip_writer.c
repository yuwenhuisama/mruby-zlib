#include "gzip.h"

#include <string.h>
#include <time.h>

static void
writer_make_header(mrb_state *mrb, mrb_value self, mrb_gzip_state *gz)
{
  unsigned char header[10];
  unsigned char flags = 0;
  unsigned char extra_flags = 0;
  mrb_value name;
  mrb_value comment;

  if (gz->header_written) return;

  name = mrb_iv_get(mrb, self, mrb_intern_lit(mrb, "@orig_name"));
  comment = mrb_iv_get(mrb, self, mrb_intern_lit(mrb, "@comment"));
  if (!mrb_nil_p(name)) flags |= MRB_GZIP_FLAG_ORIG_NAME;
  if (!mrb_nil_p(comment)) flags |= MRB_GZIP_FLAG_COMMENT;

  if (gz->mtime == 0) {
    gz->mtime = (int64_t)time(NULL);
  }
  if (gz->level == Z_BEST_SPEED) {
    extra_flags = MRB_GZIP_EXTRA_FAST;
  }
  else if (gz->level == Z_BEST_COMPRESSION) {
    extra_flags = MRB_GZIP_EXTRA_SLOW;
  }

  header[0] = 0x1f;
  header[1] = 0x8b;
  header[2] = 8;
  header[3] = flags;
  mrb_gzip_set32((uint32_t)gz->mtime, &header[4]);
  header[8] = extra_flags;
  header[9] = (unsigned char)gz->os_code;

  mrb_gzip_write_io(mrb, self, header, sizeof(header));
  if (!mrb_nil_p(name)) {
    mrb_gzip_write_io(mrb, self, (const unsigned char *)RSTRING_PTR(name),
        (size_t)RSTRING_LEN(name));
    mrb_gzip_write_io(mrb, self, (const unsigned char *)"", 1);
  }
  if (!mrb_nil_p(comment)) {
    mrb_gzip_write_io(mrb, self, (const unsigned char *)RSTRING_PTR(comment),
        (size_t)RSTRING_LEN(comment));
    mrb_gzip_write_io(mrb, self, (const unsigned char *)"", 1);
  }
  gz->header_written = 1;
}

static void
writer_deflate(mrb_state *mrb, mrb_value self, mrb_gzip_state *gz,
    const unsigned char *data, size_t length, int flush)
{
  size_t remaining = length;
  const unsigned char *cursor = data;

  if (!gz->header_written) {
    writer_make_header(mrb, self, gz);
  }
  if (gz->finished) return;

  for (;;) {
    int result;
    size_t produced;

    if (gz->stream.avail_in == 0 && remaining > 0) {
      uInt chunk = remaining > (size_t)UINT32_MAX ? UINT32_MAX : (uInt)remaining;
      gz->stream.next_in = (Bytef *)cursor;
      gz->stream.avail_in = chunk;
      cursor += chunk;
      remaining -= chunk;
    }

    mrb_gzip_out_reserve(mrb, gz, MRB_GZIP_OUT_SIZE);
    gz->stream.next_out = gz->out_buf;
    gz->stream.avail_out = MRB_GZIP_OUT_SIZE;

    result = deflate(&gz->stream, flush);
    produced = MRB_GZIP_OUT_SIZE - gz->stream.avail_out;
    if (produced > 0) {
      mrb_gzip_write_io(mrb, self, gz->out_buf, produced);
    }

    if (result == Z_STREAM_END) {
      gz->finished = 1;
      break;
    }
    if (result != Z_OK) {
      if (result == Z_BUF_ERROR && flush != Z_FINISH &&
          produced == 0 && gz->stream.avail_in == 0) {
        break;
      }
      mrb_gzip_raise_zlib(mrb, gz, result);
    }

    if (flush == Z_FINISH) {
      if (produced == 0 && gz->stream.avail_in == 0 &&
          gz->stream.avail_out == MRB_GZIP_OUT_SIZE) {
        break;
      }
      continue;
    }
    if (gz->stream.avail_in == 0 && remaining == 0 &&
        gz->stream.avail_out > 0) {
      break;
    }
  }
}

static void
writer_emit(mrb_state *mrb, mrb_value self, mrb_gzip_state *gz,
    const unsigned char *data, size_t length)
{
  if (gz->finished && length > 0) {
    mrb_gzip_raise(mrb,
        mrb_class_get_under(mrb, mrb_module_get(mrb, "Zlib"), "StreamError"),
        "stream is finished");
  }
  if (!gz->header_written) {
    writer_make_header(mrb, self, gz);
  }
  if (length > 0 || gz->sync) {
    if (length > 0) {
      mrb_gzip_update_crc(mrb, gz, data, length);
    }
    writer_deflate(mrb, self, gz, data, length,
        gz->sync ? Z_SYNC_FLUSH : Z_NO_FLUSH);
    if (gz->sync) {
      mrb_gzip_flush_io(mrb, self);
    }
  }
  gz->written_total += length;
}

static mrb_int
writer_write_value(mrb_state *mrb, mrb_value self, mrb_gzip_state *gz,
    mrb_value value)
{
  mrb_value string;

  if (mrb_string_p(value)) {
    string = value;
  }
  else {
    string = mrb_obj_as_string(mrb, value);
  }
  mrb_gc_protect(mrb, string);
  writer_emit(mrb, self, gz, (const unsigned char *)RSTRING_PTR(string),
      (size_t)RSTRING_LEN(string));
  return RSTRING_LEN(string);
}

static mrb_value
writer_initialize(mrb_state *mrb, mrb_value self)
{
  mrb_value io;
  mrb_value level = mrb_nil_value();
  mrb_value strategy = mrb_nil_value();
  mrb_gzip_state *gz;
  int level_value = Z_DEFAULT_COMPRESSION;
  int strategy_value = Z_DEFAULT_STRATEGY;
  int result;

  mrb_get_args(mrb, "o|oo", &io, &level, &strategy);
  if (!mrb_nil_p(level)) {
    level_value = (int)mrb_gzip_to_int(mrb, level);
  }
  if (!mrb_nil_p(strategy)) {
    strategy_value = (int)mrb_gzip_to_int(mrb, strategy);
  }

  gz = mrb_gzip_state_new(mrb, self, 1);
  gz->level = level_value;
  result = deflateInit2(&gz->stream, level_value, Z_DEFLATED,
      MRB_GZIP_WINDOW_BITS, 8, strategy_value);
  if (result != Z_OK) {
    mrb_gzip_raise_zlib(mrb, gz, result);
  }
  gz->stream_initialized = 1;

  mrb_iv_set(mrb, self, mrb_intern_lit(mrb, "@io"), io);
  mrb_gzip_define_path(mrb, self, io);
  return self;
}

static mrb_value
writer_flush(mrb_state *mrb, mrb_value self)
{
  mrb_value flush_value = mrb_nil_value();
  mrb_gzip_state *gz;
  int flush = Z_SYNC_FLUSH;

  mrb_get_args(mrb, "|o", &flush_value);
  if (!mrb_nil_p(flush_value)) {
    flush = (int)mrb_gzip_to_int(mrb, flush_value);
  }
  gz = mrb_gzip_get(mrb, self);
  if (!gz->header_written) {
    writer_make_header(mrb, self, gz);
  }
  if (flush != Z_NO_FLUSH) {
    writer_deflate(mrb, self, gz, NULL, 0, flush);
  }
  mrb_gzip_flush_io(mrb, self);
  return self;
}

static mrb_value
writer_write(mrb_state *mrb, mrb_value self)
{
  mrb_value value;
  mrb_gzip_state *gz;

  mrb_get_args(mrb, "o", &value);
  gz = mrb_gzip_get(mrb, self);
  return mrb_int_value(mrb, writer_write_value(mrb, self, gz, value));
}

static mrb_value
writer_putc(mrb_state *mrb, mrb_value self)
{
  mrb_value value;
  mrb_gzip_state *gz;
  unsigned char byte;

  mrb_get_args(mrb, "o", &value);
  gz = mrb_gzip_get(mrb, self);
  byte = mrb_gzip_to_char(mrb, value);
  writer_emit(mrb, self, gz, &byte, 1);
  return value;
}

static mrb_value
writer_addstr(mrb_state *mrb, mrb_value self)
{
  mrb_value value;
  mrb_gzip_state *gz;

  mrb_get_args(mrb, "o", &value);
  gz = mrb_gzip_get(mrb, self);
  writer_write_value(mrb, self, gz, value);
  return self;
}

static mrb_value
writer_print(mrb_state *mrb, mrb_value self)
{
  mrb_value *argv;
  mrb_int argc;
  mrb_int index;
  mrb_gzip_state *gz = mrb_gzip_get(mrb, self);

  mrb_get_args(mrb, "*", &argv, &argc);
  for (index = 0; index < argc; index++) {
    writer_write_value(mrb, self, gz, argv[index]);
  }
  return mrb_nil_value();
}

static mrb_value
writer_printf(mrb_state *mrb, mrb_value self)
{
  mrb_value *argv;
  mrb_int argc;
  mrb_value formatted;
  mrb_gzip_state *gz = mrb_gzip_get(mrb, self);

  mrb_get_args(mrb, "*", &argv, &argc);
  formatted = mrb_funcall_argv(mrb, mrb_top_self(mrb),
      mrb_intern_lit(mrb, "sprintf"), argc, argv);
  mrb_gc_protect(mrb, formatted);
  writer_write_value(mrb, self, gz, formatted);
  return mrb_nil_value();
}

static void
writer_puts_value(mrb_state *mrb, mrb_value self, mrb_gzip_state *gz,
    mrb_value value)
{
  if (mrb_type(value) == MRB_TT_ARRAY) {
    mrb_int length = RARRAY_LEN(value);
    mrb_int index;
    for (index = 0; index < length; index++) {
      writer_puts_value(mrb, self, gz, mrb_ary_entry(value, index));
    }
    return;
  }

  {
    mrb_value string = mrb_obj_as_string(mrb, value);
    mrb_int length;
    int newline;

    mrb_gc_protect(mrb, string);
    length = RSTRING_LEN(string);
    newline = length == 0 || RSTRING_PTR(string)[length - 1] != '\n';
    writer_write_value(mrb, self, gz, string);
    if (newline) {
      writer_emit(mrb, self, gz, (const unsigned char *)"\n", 1);
    }
  }
}

static mrb_value
writer_puts(mrb_state *mrb, mrb_value self)
{
  mrb_value *argv;
  mrb_int argc;
  mrb_int index;
  mrb_gzip_state *gz = mrb_gzip_get(mrb, self);

  mrb_get_args(mrb, "*", &argv, &argc);
  if (argc == 0) {
    writer_emit(mrb, self, gz, (const unsigned char *)"\n", 1);
    return mrb_nil_value();
  }
  for (index = 0; index < argc; index++) {
    writer_puts_value(mrb, self, gz, argv[index]);
  }
  return mrb_nil_value();
}

static mrb_value
writer_pos(mrb_state *mrb, mrb_value self)
{
  mrb_gzip_state *gz = mrb_gzip_get(mrb, self);
  return mrb_int_value(mrb, (mrb_int)gz->written_total);
}

static mrb_value
writer_set_mtime(mrb_state *mrb, mrb_value self)
{
  mrb_value value;
  mrb_gzip_state *gz;

  mrb_get_args(mrb, "o", &value);
  gz = mrb_gzip_get(mrb, self);
  if (gz->header_written) {
    mrb_gzip_raise(mrb, mrb_gzip_error_class, "header is already written");
  }
  gz->mtime = (int64_t)mrb_gzip_to_int(mrb, value);
  return value;
}

static mrb_value
writer_set_orig_name(mrb_state *mrb, mrb_value self)
{
  mrb_value value;
  mrb_value string;
  mrb_gzip_state *gz;
  const char *pointer;
  mrb_int length;

  mrb_get_args(mrb, "o", &value);
  gz = mrb_gzip_get(mrb, self);
  if (gz->header_written) {
    mrb_gzip_raise(mrb, mrb_gzip_error_class, "header is already written");
  }
  string = mrb_ensure_string_type(mrb, value);
  mrb_gc_protect(mrb, string);
  pointer = RSTRING_PTR(string);
  length = RSTRING_LEN(string);
  {
    const char *zero = (const char *)memchr(pointer, '\0', (size_t)length);
    if (zero) length = (mrb_int)(zero - pointer);
  }
  mrb_iv_set(mrb, self, mrb_intern_lit(mrb, "@orig_name"),
      mrb_str_new(mrb, pointer, length));
  return value;
}

static mrb_value
writer_set_comment(mrb_state *mrb, mrb_value self)
{
  mrb_value value;
  mrb_value string;
  mrb_gzip_state *gz;
  const char *pointer;
  mrb_int length;

  mrb_get_args(mrb, "o", &value);
  gz = mrb_gzip_get(mrb, self);
  if (gz->header_written) {
    mrb_gzip_raise(mrb, mrb_gzip_error_class, "header is already written");
  }
  string = mrb_ensure_string_type(mrb, value);
  mrb_gc_protect(mrb, string);
  pointer = RSTRING_PTR(string);
  length = RSTRING_LEN(string);
  {
    const char *zero = (const char *)memchr(pointer, '\0', (size_t)length);
    if (zero) length = (mrb_int)(zero - pointer);
  }
  mrb_iv_set(mrb, self, mrb_intern_lit(mrb, "@comment"),
      mrb_str_new(mrb, pointer, length));
  return value;
}

mrb_value
mrb_gzip_writer_finish(mrb_state *mrb, mrb_value self, mrb_gzip_state *gz,
    int close_io)
{
  mrb_value io = mrb_gzip_io(mrb, self);
  unsigned char footer[8];
  int result;

  if (mrb_nil_p(io)) mrb_gzip_raise_closed(mrb);
  mrb_gc_protect(mrb, io);

  if (!gz->header_written) {
    writer_make_header(mrb, self, gz);
  }
  if (!gz->finished) {
    writer_deflate(mrb, self, gz, NULL, 0, Z_FINISH);
  }

  mrb_gzip_set32(gz->crc, &footer[0]);
  mrb_gzip_set32((uint32_t)gz->written_total, &footer[4]);
  mrb_gzip_write_io(mrb, self, footer, sizeof(footer));

  result = deflateEnd(&gz->stream);
  gz->stream_initialized = 0;
  gz->ended = 1;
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
writer_s_open(mrb_state *mrb, mrb_value self)
{
  mrb_value filename;
  mrb_value level = mrb_nil_value();
  mrb_value strategy = mrb_nil_value();
  mrb_value block = mrb_nil_value();
  mrb_value argv[3];

  mrb_get_args(mrb, "o|oo&", &filename, &level, &strategy, &block);
  argv[0] = filename;
  argv[1] = level;
  argv[2] = strategy;
  return mrb_gzip_open(mrb, self, "wb", 3, argv, block);
}

void
mrb_gzip_define_writer(mrb_state *mrb)
{
  struct RClass *writer = mrb_gzip_writer_class;

  mrb_define_class_method(mrb, writer, "open", writer_s_open,
      MRB_ARGS_ARG(1, 2));
  mrb_define_method(mrb, writer, "initialize", writer_initialize,
      MRB_ARGS_ARG(1, 2));
  mrb_define_method(mrb, writer, "flush", writer_flush, MRB_ARGS_OPT(1));
  mrb_define_method(mrb, writer, "write", writer_write, MRB_ARGS_REQ(1));
  mrb_define_method(mrb, writer, "putc", writer_putc, MRB_ARGS_REQ(1));
  mrb_define_method(mrb, writer, "<<", writer_addstr, MRB_ARGS_REQ(1));
  mrb_define_method(mrb, writer, "printf", writer_printf, MRB_ARGS_ANY());
  mrb_define_method(mrb, writer, "print", writer_print, MRB_ARGS_ANY());
  mrb_define_method(mrb, writer, "puts", writer_puts, MRB_ARGS_ANY());
  mrb_define_method(mrb, writer, "pos", writer_pos, MRB_ARGS_NONE());
  mrb_define_method(mrb, writer, "tell", writer_pos, MRB_ARGS_NONE());
  mrb_define_method(mrb, writer, "mtime=", writer_set_mtime,
      MRB_ARGS_REQ(1));
  mrb_define_method(mrb, writer, "orig_name=", writer_set_orig_name,
      MRB_ARGS_REQ(1));
  mrb_define_method(mrb, writer, "comment=", writer_set_comment,
      MRB_ARGS_REQ(1));
}
