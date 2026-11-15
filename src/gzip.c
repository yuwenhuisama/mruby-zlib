#include "gzip.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

struct RClass *mrb_gzip_file_class = NULL;
struct RClass *mrb_gzip_reader_class = NULL;
struct RClass *mrb_gzip_writer_class = NULL;
struct RClass *mrb_gzip_error_class = NULL;
struct RClass *mrb_gzip_crc_error_class = NULL;
struct RClass *mrb_gzip_length_error_class = NULL;
struct RClass *mrb_gzip_nofooter_class = NULL;

static void
mrb_gzip_state_free(mrb_state *mrb, void *pointer)
{
  mrb_gzip_state *gz = (mrb_gzip_state *)pointer;

  if (!gz) return;
  if (gz->stream_initialized && !gz->ended) {
    if (gz->writer) {
      deflateEnd(&gz->stream);
    }
    else {
      inflateEnd(&gz->stream);
    }
  }
  if (gz->in_buf) mrb_free(mrb, gz->in_buf);
  if (gz->out_buf) mrb_free(mrb, gz->out_buf);
  mrb_free(mrb, gz);
}

const struct mrb_data_type mrb_gzip_data_type = {
  "Zlib::GzipFile", mrb_gzip_state_free
};

mrb_gzip_state *
mrb_gzip_state_new(mrb_state *mrb, mrb_value self, int writer)
{
  mrb_gzip_state *old = (mrb_gzip_state *)DATA_PTR(self);
  mrb_gzip_state *gz;

  if (old) {
    mrb_gzip_state_free(mrb, old);
    DATA_PTR(self) = NULL;
  }

  gz = (mrb_gzip_state *)mrb_calloc(mrb, 1, sizeof(*gz));
  gz->writer = writer;
  gz->level = Z_DEFAULT_COMPRESSION;
  gz->mtime = 0;
  gz->os_code = MRB_GZIP_OS_CODE;
  gz->crc = (uint32_t)crc32(0L, Z_NULL, 0);
  mrb_data_init(self, gz, &mrb_gzip_data_type);
  return gz;
}

mrb_gzip_state *
mrb_gzip_get(mrb_state *mrb, mrb_value self)
{
  mrb_gzip_state *gz = DATA_GET_PTR(mrb, self, &mrb_gzip_data_type, mrb_gzip_state);

  if (!gz || gz->ended) {
    mrb_gzip_raise_closed(mrb);
  }
  return gz;
}

void
mrb_gzip_raise(mrb_state *mrb, struct RClass *klass, const char *message)
{
  mrb_raise(mrb, klass, message);
}

void
mrb_gzip_raisef(mrb_state *mrb, struct RClass *klass, const char *format, ...)
{
  char message[512];
  va_list args;

  va_start(args, format);
  vsnprintf(message, sizeof(message), format, args);
  va_end(args);
  mrb_raise(mrb, klass, message);
}

void
mrb_gzip_raise_closed(mrb_state *mrb)
{
  mrb_gzip_raise(mrb, mrb_gzip_error_class, "closed gzip stream");
}

void
mrb_gzip_raise_negative_length(mrb_state *mrb, mrb_int length)
{
  mrb_gzip_raisef(mrb, mrb_class_get(mrb, "ArgumentError"),
      "negative length %ld given", (long)length);
}

static struct RClass *
mrb_gzip_zlib_error_class(mrb_state *mrb, const char *name)
{
  struct RClass *zlib = mrb_module_get(mrb, "Zlib");
  mrb_sym symbol = mrb_intern_cstr(mrb, name);

  if (mrb_const_defined_at(mrb, mrb_obj_value(zlib), symbol)) {
    return mrb_class_get_under(mrb, zlib, name);
  }
  return mrb_class_get_under(mrb, zlib, "Error");
}

void
mrb_gzip_raise_zlib(mrb_state *mrb, mrb_gzip_state *gz, int error)
{
  const char *name;
  struct RClass *klass;
  char message[256];

  switch (error) {
    case Z_STREAM_END: name = "StreamEnd"; break;
    case Z_NEED_DICT: name = "NeedDict"; break;
    case Z_STREAM_ERROR: name = "StreamError"; break;
    case Z_DATA_ERROR: name = "DataError"; break;
    case Z_BUF_ERROR: name = "BufError"; break;
    case Z_VERSION_ERROR: name = "VersionError"; break;
    case Z_MEM_ERROR: name = "MemError"; break;
    default: name = "Error"; break;
  }
  klass = mrb_gzip_zlib_error_class(mrb, name);
  snprintf(message, sizeof(message), "zlib error (%d): %s",
      error, gz->stream.msg ? gz->stream.msg : "");
  mrb_raise(mrb, klass, message);
}

mrb_value
mrb_gzip_io(mrb_state *mrb, mrb_value self)
{
  return mrb_iv_get(mrb, self, mrb_intern_lit(mrb, "@io"));
}

mrb_value
mrb_gzip_path(mrb_state *mrb, mrb_value self)
{
  return mrb_iv_get(mrb, self, mrb_intern_lit(mrb, "@path"));
}

void
mrb_gzip_define_path(mrb_state *mrb, mrb_value self, mrb_value io)
{
  struct RClass *singleton;

  mrb_value path;

  if (mrb_nil_p(io) ||
      !mrb_respond_to(mrb, io, mrb_intern_lit(mrb, "path"))) {
    return;
  }
  path = mrb_funcall(mrb, io, "path", 0);
  mrb_gc_protect(mrb, path);
  mrb_iv_set(mrb, self, mrb_intern_lit(mrb, "@path"), path);
  singleton = mrb_singleton_class_ptr(mrb, self);
  mrb_define_method(mrb, singleton, "path", mrb_gzip_path, MRB_ARGS_NONE());
}

mrb_value
mrb_gzip_time(mrb_state *mrb, mrb_int seconds)
{
  mrb_sym time_symbol = mrb_intern_lit(mrb, "Time");

  if (mrb_const_defined_at(mrb, mrb_obj_value(mrb->object_class), time_symbol)) {
    struct RClass *time_class = mrb_class_get(mrb, "Time");
    return mrb_funcall(mrb, mrb_obj_value(time_class), "at", 1,
        mrb_int_value(mrb, seconds));
  }
  return mrb_int_value(mrb, seconds);
}

void
mrb_gzip_out_reserve(mrb_state *mrb, mrb_gzip_state *gz, size_t need)
{
  size_t capacity;

  if (gz->out_capa >= need) return;
  capacity = gz->out_capa ? gz->out_capa : MRB_GZIP_OUT_SIZE;
  while (capacity < need) {
    if (capacity > SIZE_MAX / 2) {
      capacity = need;
      break;
    }
    capacity *= 2;
  }
  if (gz->out_buf) {
    gz->out_buf = (unsigned char *)mrb_realloc(mrb, gz->out_buf, capacity);
  }
  else {
    gz->out_buf = (unsigned char *)mrb_malloc(mrb, capacity);
  }
  gz->out_capa = capacity;
}

void
mrb_gzip_in_reserve(mrb_state *mrb, mrb_gzip_state *gz, size_t need)
{
  size_t capacity;

  if (gz->in_capa >= need) return;
  capacity = gz->in_capa ? gz->in_capa : MRB_GZIP_READ_SIZE;
  while (capacity < need) {
    if (capacity > SIZE_MAX / 2) {
      capacity = need;
      break;
    }
    capacity *= 2;
  }
  if (gz->in_buf) {
    gz->in_buf = (unsigned char *)mrb_realloc(mrb, gz->in_buf, capacity);
  }
  else {
    gz->in_buf = (unsigned char *)mrb_malloc(mrb, capacity);
  }
  gz->in_capa = capacity;
}

void
mrb_gzip_in_append(mrb_state *mrb, mrb_gzip_state *gz,
    const unsigned char *data, size_t length)
{
  if (length == 0) return;
  mrb_gzip_in_reserve(mrb, gz, gz->in_len + length);
  memcpy(gz->in_buf + gz->in_len, data, length);
  gz->in_len += length;
}

void
mrb_gzip_in_discard(mrb_gzip_state *gz, size_t length)
{
  if (length >= gz->in_len) {
    gz->in_len = 0;
    return;
  }
  memmove(gz->in_buf, gz->in_buf + length, gz->in_len - length);
  gz->in_len -= length;
}

typedef struct {
  unsigned char *copy;
  size_t length;
  mrb_value io;
} gzip_write_args;

static mrb_value
gzip_write_body(mrb_state *mrb, void *pointer)
{
  gzip_write_args *args = (gzip_write_args *)pointer;
  size_t offset = 0;

  while (offset < args->length) {
    size_t remaining = args->length - offset;
    mrb_int chunk = remaining > (size_t)INT32_MAX ? INT32_MAX : (mrb_int)remaining;
    mrb_value string = mrb_str_new(mrb,
        (const char *)args->copy + offset, chunk);
    mrb_value result = mrb_funcall(mrb, args->io, "write", 1, string);
    mrb_int written = mrb_integer_p(result) ? mrb_integer(result) : chunk;

    if (written <= 0) break;
    if (written > chunk) written = chunk;
    offset += (size_t)written;
  }
  return mrb_nil_value();
}

void
mrb_gzip_write_io(mrb_state *mrb, mrb_value self,
    const unsigned char *data, size_t length)
{
  mrb_value io = mrb_gzip_io(mrb, self);
  gzip_write_args args;
  mrb_value result;
  mrb_bool error = FALSE;

  if (mrb_nil_p(io)) mrb_gzip_raise_closed(mrb);
  if (length == 0) return;

  /* Ruby can run arbitrary code through IO#write, so never hand zlib or the
   * IO call a pointer into GC-managed storage. */
  args.copy = (unsigned char *)mrb_malloc(mrb, length);
  args.length = length;
  args.io = io;
  memcpy(args.copy, data, length);

  result = mrb_protect_error(mrb, gzip_write_body, &args, &error);
  mrb_free(mrb, args.copy);
  if (error) {
    mrb->exc = NULL;
    mrb_exc_raise(mrb, result);
  }
}

void
mrb_gzip_flush_io(mrb_state *mrb, mrb_value self)
{
  mrb_value io = mrb_gzip_io(mrb, self);

  if (!mrb_nil_p(io) && mrb_respond_to(mrb, io, mrb_intern_lit(mrb, "flush"))) {
    mrb_funcall(mrb, io, "flush", 0);
  }
}

void
mrb_gzip_update_crc(mrb_state *mrb, mrb_gzip_state *gz,
    const unsigned char *data, size_t length)
{
  (void)mrb;
  while (length > 0) {
    uInt chunk = length > (size_t)UINT32_MAX ? UINT32_MAX : (uInt)length;
    gz->crc = (uint32_t)crc32(gz->crc, data, chunk);
    data += chunk;
    length -= chunk;
  }
}

uint16_t
mrb_gzip_get16(const unsigned char *data)
{
  return (uint16_t)(data[0] | ((uint16_t)data[1] << 8));
}

uint32_t
mrb_gzip_get32(const unsigned char *data)
{
  return (uint32_t)data[0] |
      ((uint32_t)data[1] << 8) |
      ((uint32_t)data[2] << 16) |
      ((uint32_t)data[3] << 24);
}

void
mrb_gzip_set32(uint32_t value, unsigned char *data)
{
  data[0] = (unsigned char)(value & 0xff);
  data[1] = (unsigned char)((value >> 8) & 0xff);
  data[2] = (unsigned char)((value >> 16) & 0xff);
  data[3] = (unsigned char)((value >> 24) & 0xff);
}

mrb_int
mrb_gzip_to_int(mrb_state *mrb, mrb_value value)
{
  if (mrb_integer_p(value)) return mrb_integer(value);
  if (mrb_float_p(value)) return (mrb_int)mrb_float(value);
  if (mrb_respond_to(mrb, value, mrb_intern_lit(mrb, "to_int"))) {
    return mrb_as_int(mrb, value);
  }
  if (mrb_const_defined_at(mrb, mrb_obj_value(mrb->object_class),
        mrb_intern_lit(mrb, "Time"))) {
    struct RClass *time_class = mrb_class_get(mrb, "Time");
    if (mrb_obj_is_kind_of(mrb, value, time_class)) {
      mrb_value integer = mrb_funcall(mrb, value, "to_i", 0);
      return mrb_as_int(mrb, integer);
    }
  }
  mrb_raise(mrb, mrb_class_get(mrb, "TypeError"),
      "no implicit conversion into Integer");
}

unsigned char
mrb_gzip_to_char(mrb_state *mrb, mrb_value value)
{
  if (mrb_string_p(value)) {
    if (RSTRING_LEN(value) == 0) return 0;
    return (unsigned char)RSTRING_PTR(value)[0];
  }
  return (unsigned char)mrb_gzip_to_int(mrb, value);
}

/*--------------------------------------------------------------------------
 * Class construction helpers
 *------------------------------------------------------------------------*/

typedef struct {
  mrb_value klass;
  mrb_int argc;
  mrb_value *argv;
} gzip_new_args;

typedef struct {
  mrb_value block;
  mrb_value object;
} gzip_yield_args;

static mrb_value
gzip_new_body(mrb_state *mrb, void *pointer)
{
  gzip_new_args *args = (gzip_new_args *)pointer;
  return mrb_funcall_argv(mrb, args->klass,
      mrb_intern_lit(mrb, "new"), args->argc, args->argv);
}

static mrb_value
gzip_yield_body(mrb_state *mrb, void *pointer)
{
  gzip_yield_args *args = (gzip_yield_args *)pointer;
  return mrb_yield(mrb, args->block, args->object);
}

static mrb_value
gzip_close_body(mrb_state *mrb, void *pointer)
{
  mrb_value object = *(mrb_value *)pointer;
  return mrb_funcall(mrb, object, "close", 0);
}

static void
gzip_close_io(mrb_state *mrb, mrb_value io)
{
  if (!mrb_nil_p(io) &&
      mrb_respond_to(mrb, io, mrb_intern_lit(mrb, "close"))) {
    mrb_funcall(mrb, io, "close", 0);
  }
}

static mrb_value
gzip_yield_and_close(mrb_state *mrb, mrb_value object, mrb_value block)
{
  gzip_yield_args args;
  mrb_bool body_error = FALSE;
  mrb_bool close_error = FALSE;
  mrb_value body_result;
  mrb_value close_result;

  args.block = block;
  args.object = object;
  body_result = mrb_protect_error(mrb, gzip_yield_body, &args, &body_error);
  if (body_error) {
    mrb->exc = NULL;
  }
  mrb_gc_protect(mrb, body_result);

  close_result = mrb_protect_error(mrb, gzip_close_body, &object, &close_error);
  if (close_error) {
    mrb->exc = NULL;
    mrb_exc_raise(mrb, close_result);
  }
  if (body_error) {
    mrb_exc_raise(mrb, body_result);
  }
  return body_result;
}

mrb_value
mrb_gzip_wrap(mrb_state *mrb, mrb_value klass, mrb_int argc,
    mrb_value *argv, mrb_value block)
{
  mrb_value object;
  int arena = mrb_gc_arena_save(mrb);

  if (argc < 1) {
    mrb_raise(mrb, mrb_class_get(mrb, "ArgumentError"),
        "wrong number of arguments (0 for 1)");
  }
  object = mrb_funcall_argv(mrb, klass,
      mrb_intern_lit(mrb, "new"), argc, argv);
  mrb_gc_protect(mrb, object);

  if (!mrb_nil_p(block)) {
    object = gzip_yield_and_close(mrb, object, block);
  }
  mrb_gc_arena_restore(mrb, arena);
  return object;
}

mrb_value
mrb_gzip_open(mrb_state *mrb, mrb_value klass, const char *mode,
    mrb_int argc, mrb_value *argv, mrb_value block)
{
  struct RClass *file_class = mrb_class_get(mrb, "File");
  mrb_value filename = argv[0];
  mrb_value mode_value = mrb_str_new_cstr(mrb, mode);
  mrb_value io;
  mrb_value *new_argv;
  mrb_value object;
  gzip_new_args args;
  mrb_bool error = FALSE;
  mrb_int index;
  int arena = mrb_gc_arena_save(mrb);

  mrb_gc_protect(mrb, filename);
  io = mrb_funcall(mrb, mrb_obj_value(file_class), "open", 2,
      filename, mode_value);
  mrb_gc_protect(mrb, io);

  new_argv = (mrb_value *)mrb_malloc(mrb, sizeof(mrb_value) * (size_t)argc);
  new_argv[0] = io;
  for (index = 1; index < argc; index++) {
    new_argv[index] = argv[index];
    mrb_gc_protect(mrb, new_argv[index]);
  }
  args.klass = klass;
  args.argc = argc;
  args.argv = new_argv;
  object = mrb_protect_error(mrb, gzip_new_body, &args, &error);
  mrb_free(mrb, new_argv);

  if (error) {
    mrb->exc = NULL;
    mrb_gc_protect(mrb, object);
    gzip_close_io(mrb, io);
    mrb_exc_raise(mrb, object);
  }
  mrb_gc_protect(mrb, object);

  if (!mrb_nil_p(block)) {
    object = gzip_yield_and_close(mrb, object, block);
  }
  mrb_gc_arena_restore(mrb, arena);
  return object;
}

/*--------------------------------------------------------------------------
 * Zlib::GzipFile
 *------------------------------------------------------------------------*/

static mrb_value
gzip_file_initialize(mrb_state *mrb, mrb_value self)
{
  (void)self;
  mrb_raise(mrb, mrb_class_get(mrb, "TypeError"),
      "allocator undefined for Zlib::GzipFile");
}

static mrb_value
gzip_file_to_io(mrb_state *mrb, mrb_value self)
{
  mrb_gzip_get(mrb, self);
  return mrb_gzip_io(mrb, self);
}

static mrb_value
gzip_file_crc(mrb_state *mrb, mrb_value self)
{
  mrb_gzip_state *gz = mrb_gzip_get(mrb, self);
  return mrb_int_value(mrb, (mrb_int)gz->crc);
}

static mrb_value
gzip_file_mtime(mrb_state *mrb, mrb_value self)
{
  mrb_gzip_state *gz = mrb_gzip_get(mrb, self);
  return mrb_gzip_time(mrb, (mrb_int)gz->mtime);
}

static mrb_value
gzip_file_level(mrb_state *mrb, mrb_value self)
{
  mrb_gzip_state *gz = mrb_gzip_get(mrb, self);
  return mrb_int_value(mrb, (mrb_int)gz->level);
}

static mrb_value
gzip_file_os_code(mrb_state *mrb, mrb_value self)
{
  mrb_gzip_state *gz = mrb_gzip_get(mrb, self);
  return mrb_int_value(mrb, (mrb_int)gz->os_code);
}

static mrb_value
gzip_file_string_ivar(mrb_state *mrb, mrb_value self, const char *name)
{
  mrb_value value = mrb_iv_get(mrb, self, mrb_intern_cstr(mrb, name));
  if (mrb_nil_p(value)) return mrb_nil_value();
  return mrb_str_dup(mrb, value);
}

static mrb_value
gzip_file_orig_name(mrb_state *mrb, mrb_value self)
{
  mrb_gzip_get(mrb, self);
  return gzip_file_string_ivar(mrb, self, "@orig_name");
}

static mrb_value
gzip_file_comment(mrb_state *mrb, mrb_value self)
{
  mrb_gzip_get(mrb, self);
  return gzip_file_string_ivar(mrb, self, "@comment");
}

static mrb_value
gzip_file_close(mrb_state *mrb, mrb_value self)
{
  mrb_gzip_state *gz = mrb_gzip_get(mrb, self);

  return gz->writer
      ? mrb_gzip_writer_finish(mrb, self, gz, 1)
      : mrb_gzip_reader_finish(mrb, self, gz, 1);
}

static mrb_value
gzip_file_finish(mrb_state *mrb, mrb_value self)
{
  mrb_gzip_state *gz = mrb_gzip_get(mrb, self);

  return gz->writer
      ? mrb_gzip_writer_finish(mrb, self, gz, 0)
      : mrb_gzip_reader_finish(mrb, self, gz, 0);
}

static mrb_value
gzip_file_closed_p(mrb_state *mrb, mrb_value self)
{
  return mrb_bool_value(mrb_nil_p(mrb_gzip_io(mrb, self)));
}

static mrb_value
gzip_file_sync(mrb_state *mrb, mrb_value self)
{
  mrb_gzip_state *gz = mrb_gzip_get(mrb, self);
  return mrb_bool_value(gz->sync != 0);
}

static mrb_value
gzip_file_set_sync(mrb_state *mrb, mrb_value self)
{
  mrb_value mode;
  mrb_gzip_state *gz;

  mrb_get_args(mrb, "o", &mode);
  gz = mrb_gzip_get(mrb, self);
  gz->sync = mrb_test(mode) ? 1 : 0;
  return mode;
}

static mrb_value
gzip_file_wrap(mrb_state *mrb, mrb_value self)
{
  mrb_value *argv;
  mrb_int argc;
  mrb_value block = mrb_nil_value();

  mrb_get_args(mrb, "*&", &argv, &argc, &block);
  return mrb_gzip_wrap(mrb, self, argc, argv, block);
}

static void
gzip_define_error(mrb_state *mrb, struct RClass *outer, const char *name,
    struct RClass *superclass, struct RClass **slot)
{
  mrb_sym symbol = mrb_intern_cstr(mrb, name);

  if (mrb_const_defined_at(mrb, mrb_obj_value(outer), symbol)) {
    *slot = mrb_class_get_under(mrb, outer, name);
  }
  else {
    *slot = mrb_define_class_under(mrb, outer, name, superclass);
  }
  MRB_SET_INSTANCE_TT(*slot, MRB_TT_EXCEPTION);
}

static void
gzip_define_file_class(mrb_state *mrb, struct RClass *zlib)
{
  mrb_sym file_symbol = mrb_intern_lit(mrb, "GzipFile");
  mrb_sym error_symbol = mrb_intern_lit(mrb, "Error");

  if (mrb_const_defined_at(mrb, mrb_obj_value(zlib), file_symbol)) {
    mrb_gzip_file_class = mrb_class_get_under(mrb, zlib, "GzipFile");
  }
  else {
    mrb_gzip_file_class = mrb_define_class_under(mrb, zlib, "GzipFile",
        mrb->object_class);
  }
  MRB_SET_INSTANCE_TT(mrb_gzip_file_class, MRB_TT_DATA);
  MRB_UNDEF_ALLOCATOR(mrb_gzip_file_class);

  if (mrb_const_defined_at(mrb, mrb_obj_value(mrb_gzip_file_class), error_symbol)) {
    mrb_gzip_error_class = mrb_class_get_under(mrb, mrb_gzip_file_class, "Error");
    MRB_SET_INSTANCE_TT(mrb_gzip_error_class, MRB_TT_EXCEPTION);
  }
  else {
    mrb_gzip_error_class = mrb_define_class_under(mrb, mrb_gzip_file_class,
        "Error", mrb_class_get_under(mrb, zlib, "Error"));
    MRB_SET_INSTANCE_TT(mrb_gzip_error_class, MRB_TT_EXCEPTION);
  }
  gzip_define_error(mrb, mrb_gzip_file_class, "NoFooter",
      mrb_gzip_error_class, &mrb_gzip_nofooter_class);
  gzip_define_error(mrb, mrb_gzip_file_class, "CRCError",
      mrb_gzip_error_class, &mrb_gzip_crc_error_class);
  gzip_define_error(mrb, mrb_gzip_file_class, "LengthError",
      mrb_gzip_error_class, &mrb_gzip_length_error_class);

  mrb_define_method(mrb, mrb_gzip_file_class, "initialize",
      gzip_file_initialize, MRB_ARGS_ANY());
  mrb_define_class_method(mrb, mrb_gzip_file_class, "wrap",
      gzip_file_wrap, MRB_ARGS_ANY());
  mrb_define_method(mrb, mrb_gzip_file_class, "to_io",
      gzip_file_to_io, MRB_ARGS_NONE());
  mrb_define_method(mrb, mrb_gzip_file_class, "crc",
      gzip_file_crc, MRB_ARGS_NONE());
  mrb_define_method(mrb, mrb_gzip_file_class, "mtime",
      gzip_file_mtime, MRB_ARGS_NONE());
  mrb_define_method(mrb, mrb_gzip_file_class, "level",
      gzip_file_level, MRB_ARGS_NONE());
  mrb_define_method(mrb, mrb_gzip_file_class, "os_code",
      gzip_file_os_code, MRB_ARGS_NONE());
  mrb_define_method(mrb, mrb_gzip_file_class, "orig_name",
      gzip_file_orig_name, MRB_ARGS_NONE());
  mrb_define_method(mrb, mrb_gzip_file_class, "comment",
      gzip_file_comment, MRB_ARGS_NONE());
  mrb_define_method(mrb, mrb_gzip_file_class, "close",
      gzip_file_close, MRB_ARGS_NONE());
  mrb_define_method(mrb, mrb_gzip_file_class, "finish",
      gzip_file_finish, MRB_ARGS_NONE());
  mrb_define_method(mrb, mrb_gzip_file_class, "closed?",
      gzip_file_closed_p, MRB_ARGS_NONE());
  mrb_define_method(mrb, mrb_gzip_file_class, "sync",
      gzip_file_sync, MRB_ARGS_NONE());
  mrb_define_method(mrb, mrb_gzip_file_class, "sync=",
      gzip_file_set_sync, MRB_ARGS_REQ(1));
}

void
mrb_mruby_zlib_gzip_init(mrb_state *mrb)
{
  struct RClass *zlib;
  struct RClass *reader_symbol_class;
  mrb_sym zlib_symbol = mrb_intern_lit(mrb, "Zlib");
  mrb_sym error_symbol = mrb_intern_lit(mrb, "Error");
  mrb_sym reader_symbol = mrb_intern_lit(mrb, "GzipReader");
  mrb_sym writer_symbol = mrb_intern_lit(mrb, "GzipWriter");
  mrb_sym enumerable_symbol = mrb_intern_lit(mrb, "Enumerable");

  if (mrb_const_defined_at(mrb, mrb_obj_value(mrb->object_class), zlib_symbol)) {
    zlib = mrb_module_get(mrb, "Zlib");
  }
  else {
    zlib = mrb_define_module(mrb, "Zlib");
  }
  if (!mrb_const_defined_at(mrb, mrb_obj_value(zlib), error_symbol)) {
    mrb_define_class_under(mrb, zlib, "Error",
        mrb->eStandardError_class);
  }

  gzip_define_file_class(mrb, zlib);

  if (mrb_const_defined_at(mrb, mrb_obj_value(zlib), reader_symbol)) {
    mrb_gzip_reader_class = mrb_class_get_under(mrb, zlib, "GzipReader");
  }
  else {
    mrb_gzip_reader_class = mrb_define_class_under(mrb, zlib,
        "GzipReader", mrb_gzip_file_class);
  }
  MRB_SET_INSTANCE_TT(mrb_gzip_reader_class, MRB_TT_DATA);
  MRB_DEFINE_ALLOCATOR(mrb_gzip_reader_class);
  reader_symbol_class = mrb_gzip_reader_class;

  if (mrb_const_defined_at(mrb, mrb_obj_value(zlib), writer_symbol)) {
    mrb_gzip_writer_class = mrb_class_get_under(mrb, zlib, "GzipWriter");
  }
  else {
    mrb_gzip_writer_class = mrb_define_class_under(mrb, zlib,
        "GzipWriter", mrb_gzip_file_class);
  }
  MRB_SET_INSTANCE_TT(mrb_gzip_writer_class, MRB_TT_DATA);
  MRB_DEFINE_ALLOCATOR(mrb_gzip_writer_class);

  if (mrb_const_defined_at(mrb, mrb_obj_value(mrb->object_class),
        enumerable_symbol)) {
    mrb_include_module(mrb, reader_symbol_class,
        mrb_module_get(mrb, "Enumerable"));
  }

  mrb_gzip_define_writer(mrb);
  mrb_gzip_define_reader(mrb);
}
