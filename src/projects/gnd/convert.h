#ifndef GND_CONVERT_H
#define GND_CONVERT_H
#include "base.h"

_Noreturn void conversion_error(const char *message);
int compressed_byte(void);
void gzip_begin(void);
usize gzip_read(u8 *out, usize capacity);

enum { GND_VALUE = 65536, GND_NAME = 128 };
void index_begin(void);
void index_record(const char *id);
void index_property(const char *name, const char *value, bool resource);
void index_end_record(void);
void index_finish(bool partial);
void rdf_read(usize limit);

void snapshot_write(const void *data, usize size);
void snapshot_header(const void *data, usize size);
usize snapshot_offset(void);
usize str_len(const char *s);
#endif
