/* Encoding rules shared by every ORDA client; checked against tests/spec/vectors.json. Internal. */
#ifndef ORDA_WIRE_H
#define ORDA_WIRE_H

#include "../third_party/yyjson/yyjson.h"
#include <stddef.h>

typedef struct {
    char *s; /* always a valid string once anything was added, unless oom */
    size_t n, cap;
    int oom;
} buf;

void put(buf *b, const char *data, size_t n);
void puts_(buf *b, const char *text);
void putf(buf *b, const char *format, ...);
void put_pct(buf *b, const char *text, size_t n);
void put_json(buf *b, yyjson_val *v); /* compact JSON */
int put_name(buf *b, const char *name);               /* 0 if the name is not valid */
int put_attribute(buf *b, const char *path);
int put_columns(buf *b, const char *columns);         /* "&$attributes=...", or nothing for all columns */
int put_order(buf *b, const char *order);
/* "&$filter=...&$params=...". params: NULL, an array or an object. Returns NULL, or what is wrong. */
const char *put_filter(buf *b, const char *where, yyjson_val *params);
void put_entity(buf *b, const char *dataclass, const char *key, int bracket);
int parse_date(const char *text, int *y, int *m, int *d);
char *copy(const char *text);
char *copyn(const char *text, size_t n);

/* An ORDA_ code for a response, or 0. message is filled on failure. */
int check_response(int status, yyjson_val *body, buf *message, int64_t *code);

#endif
