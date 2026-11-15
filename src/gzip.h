#ifndef MRUBY_ZLIB_GZIP_H
#define MRUBY_ZLIB_GZIP_H

#include "mruby.h"
#include "mruby/array.h"
#include "mruby/class.h"
#include "mruby/data.h"
#include "mruby/error.h"
#include "mruby/string.h"
#include "mruby/variable.h"

#include <stddef.h>
#include <stdint.h>
#include <zlib.h>

#define MRB_GZIP_OS_CODE 3
#define MRB_GZIP_READ_SIZE 8192
#define MRB_GZIP_OUT_SIZE 16384
#define MRB_GZIP_MAX_WBITS 15
#define MRB_GZIP_WINDOW_BITS (-MRB_GZIP_MAX_WBITS)

#define MRB_GZIP_FLAG_MULTIPART 0x02
#define MRB_GZIP_FLAG_EXTRA 0x04
#define MRB_GZIP_FLAG_ORIG_NAME 0x08
#define MRB_GZIP_FLAG_COMMENT 0x10
#define MRB_GZIP_FLAG_ENCRYPT 0x20
#define MRB_GZIP_FLAG_UNKNOWN 0xc0

#define MRB_GZIP_EXTRA_FAST 0x04
#define MRB_GZIP_EXTRA_SLOW 0x02

typedef struct mrb_gzip_state {
  z_stream stream;
  int writer;
  enum { GZIP_UTF8, GZIP_BYTES, GZIP_UTF16LE } encoding_mode;
  int stream_initialized;
  int ended;
  int header_written;
  int finished;
  int footer_checked;
  int sync;
  int level;
  int64_t mtime;
  int os_code;
  uint32_t crc;
  mrb_int lineno;
  mrb_int ungetc_skip;
  uint64_t produced_total;
  uint64_t written_total;
  unsigned char *in_buf;
  size_t in_len;
  size_t in_capa;
  unsigned char *out_buf;
  size_t out_len;
  size_t out_capa;
  uint64_t bytes_read_since_header;
} mrb_gzip_state;

extern const struct mrb_data_type mrb_gzip_data_type;
extern struct RClass *mrb_gzip_file_class;
extern struct RClass *mrb_gzip_reader_class;
extern struct RClass *mrb_gzip_writer_class;
extern struct RClass *mrb_gzip_error_class;
extern struct RClass *mrb_gzip_crc_error_class;
extern struct RClass *mrb_gzip_length_error_class;
extern struct RClass *mrb_gzip_nofooter_class;

void mrb_mruby_zlib_gzip_init(mrb_state *mrb);

mrb_gzip_state *mrb_gzip_state_new(mrb_state *mrb, mrb_value self, int writer);
mrb_gzip_state *mrb_gzip_get(mrb_state *mrb, mrb_value self);
void mrb_gzip_raise(mrb_state *mrb, struct RClass *klass, const char *message);
void mrb_gzip_raisef(mrb_state *mrb, struct RClass *klass, const char *format, ...);
void mrb_gzip_raise_closed(mrb_state *mrb);
void mrb_gzip_raise_zlib(mrb_state *mrb, mrb_gzip_state *gz, int error);
void mrb_gzip_raise_negative_length(mrb_state *mrb, mrb_int length);

mrb_value mrb_gzip_io(mrb_state *mrb, mrb_value self);
void mrb_gzip_define_path(mrb_state *mrb, mrb_value self, mrb_value io);
mrb_value mrb_gzip_path(mrb_state *mrb, mrb_value self);
mrb_value mrb_gzip_time(mrb_state *mrb, mrb_int seconds);

void mrb_gzip_out_reserve(mrb_state *mrb, mrb_gzip_state *gz, size_t need);
void mrb_gzip_in_reserve(mrb_state *mrb, mrb_gzip_state *gz, size_t need);
void mrb_gzip_in_append(mrb_state *mrb, mrb_gzip_state *gz, const unsigned char *data, size_t length);
void mrb_gzip_in_discard(mrb_gzip_state *gz, size_t length);
void mrb_gzip_write_io(mrb_state *mrb, mrb_value self, const unsigned char *data, size_t length);
void mrb_gzip_flush_io(mrb_state *mrb, mrb_value self);
void mrb_gzip_update_crc(mrb_state *mrb, mrb_gzip_state *gz, const unsigned char *data, size_t length);
uint16_t mrb_gzip_get16(const unsigned char *data);
uint32_t mrb_gzip_get32(const unsigned char *data);
void mrb_gzip_set32(uint32_t value, unsigned char *data);
mrb_int mrb_gzip_to_int(mrb_state *mrb, mrb_value value);
unsigned char mrb_gzip_to_char(mrb_state *mrb, mrb_value value);

mrb_value mrb_gzip_open(mrb_state *mrb, mrb_value klass, const char *mode, mrb_int argc, mrb_value *argv, mrb_value block);
mrb_value mrb_gzip_wrap(mrb_state *mrb, mrb_value klass, mrb_int argc, mrb_value *argv, mrb_value block);

mrb_value mrb_gzip_writer_finish(mrb_state *mrb, mrb_value self, mrb_gzip_state *gz, int close_io);
mrb_value mrb_gzip_reader_finish(mrb_state *mrb, mrb_value self, mrb_gzip_state *gz, int close_io);

void mrb_gzip_define_writer(mrb_state *mrb);
void mrb_gzip_define_reader(mrb_state *mrb);

#endif
