#include "wire.h"
#include "../include/orda.h"
#include <ctype.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

void put(buf *b, const char *data, size_t n) {
    if (b->oom) return;
    if (b->n + n + 1 > b->cap) {
        size_t cap = (b->n + n + 1) * 2;
        char *s = realloc(b->s, cap);
        if (!s) {
            b->oom = 1;
            return;
        }
        b->s = s;
        b->cap = cap;
    }
    if (n) memcpy(b->s + b->n, data, n);
    b->n += n;
    b->s[b->n] = 0;
}

void puts_(buf *b, const char *text) { put(b, text, strlen(text)); }

void putf(buf *b, const char *format, ...) {
    char small[128];
    va_list a;
    va_start(a, format);
    int n = vsnprintf(small, sizeof small, format, a); /* only for numbers and other short pieces */
    va_end(a);
    put(b, small, n < (int)sizeof small ? (size_t)n : sizeof small - 1);
}

void put_pct(buf *b, const char *text, size_t n) {
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)text[i];
        if (c < 128 && (isalnum(c) || strchr("-._~", c))) put(b, text + i, 1);
        else putf(b, "%%%02X", c);
    }
}

void put_json(buf *b, yyjson_val *v) {
    size_t n = 0;
    char *s = yyjson_val_write(v, 0, &n);
    if (!s) b->oom = 1;
    else put(b, s, n);
    free(s);
}

char *copyn(const char *text, size_t n) {
    char *s = malloc(n + 1);
    if (s) {
        memcpy(s, text, n);
        s[n] = 0;
    }
    return s;
}
char *copy(const char *text) { return text ? copyn(text, strlen(text)) : NULL; }

/* ---- names. Bytes above 127 are parts of UTF-8 letters */

static size_t ident(const char *s) {
    size_t n = 0;
    while (isalnum((unsigned char)s[n]) || s[n] == '_' || (unsigned char)s[n] > 127) n++;
    return isdigit((unsigned char)*s) ? 0 : n;
}
static size_t path(const char *s) {
    size_t n = ident(s), more;
    while (n && s[n] == '.' && (more = ident(s + n + 1))) n += 1 + more;
    return n;
}

int put_name(buf *b, const char *name) {
    size_t n = name ? ident(name) : 0;
    if (!n || name[n]) return 0;
    put_pct(b, name, n);
    return 1;
}
int put_attribute(buf *b, const char *s) {
    size_t n = s ? path(s) : 0;
    if (!n || s[n]) return 0;
    put_pct(b, s, n);
    return 1;
}

int put_columns(buf *b, const char *s) {
    if (!s) return 1;
    s += strspn(s, " ");
    if (!*s || !strcmp(s, "*")) return 1;
    puts_(b, "&$attributes=");
    for (;;) {
        s += strspn(s, " ");
        size_t n = *s == '*' ? 1 : path(s);
        if (!n) return 0;
        if (*s != '*' && !strncmp(s + n, ".*", 2)) n += 2;
        put_pct(b, s, n);
        s += n;
        s += strspn(s, " ");
        if (!*s) return 1;
        if (*s++ != ',') return 0;
        puts_(b, ",");
    }
}

int put_order(buf *b, const char *order) {
    if (!order || !*order) return 1;
    for (const char *s = order;;) {
        s += strspn(s, " ");
        size_t n = path(s);
        if (!n) return 0;
        s += n;
        size_t gap = strspn(s, " ");
        s += gap;
        if (gap && !strncasecmp(s, "asc", 3)) s += 3;
        else if (gap && !strncasecmp(s, "desc", 4)) s += 4;
        s += strspn(s, " ");
        if (!*s) break;
        if (*s++ != ',') return 0;
    }
    puts_(b, "&$orderby='");
    put_pct(b, order, strlen(order));
    puts_(b, "'");
    return 1;
}

/* ---- filters */

/* JSON in plain ASCII. 4D wraps $params in '...', so quotes inside strings must be \u escapes. */
static void put_param_json(buf *b, const char *s) {
    for (; *s; s++) {
        if (*s == '\\') {
            s++;
            if (*s == '"') puts_(b, "\\u0022");
            else if (*s == 'u') {
                puts_(b, "\\u");
                for (int i = 0; i < 4; i++) putf(b, "%c", tolower((unsigned char)*++s));
            } else {
                put(b, "\\", 1);
                put(b, s, 1);
            }
        } else if (*s == '\'') puts_(b, "\\u0027");
        else put(b, s, 1);
    }
}

/* Where the placeholder at s (just after ':') ends, or s if it is not one. */
static const char *placeholder(const char *s) {
    if (isdigit((unsigned char)*s)) {
        while (isdigit((unsigned char)*s)) s++;
        return s;
    }
    return s + ident(s);
}

const char *put_filter(buf *b, const char *where, yyjson_val *params) {
    const char *problem = NULL;
    size_t given = params ? yyjson_get_len(params) : 0, seen = 0;
    if (params && !yyjson_is_arr(params) && !yyjson_is_obj(params)) return "parameters must be a JSON array or object";
    /* slot[i]: for an object, the number given to its member i; for an array, whether item i was used */
    size_t *slot = calloc(given + 1, sizeof *slot);
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *values = doc ? yyjson_mut_arr(doc) : NULL;
    buf text = {0};
    if (!slot || !values) b->oom = 1;
    for (const char *s = where; !b->oom && *s;) {
        const char *end;
        if ((*s == '\'' || *s == '"') && (end = strchr(s + 1, *s))) {
            end++;
            for (; s < end; s++) {
                if (*s == '\'') puts_(&text, "\\u0027");
                else if (*s == '"') puts_(&text, "\\u0022");
                else put(&text, s, 1);
            }
            continue;
        }
        if (*s == ':' && (end = placeholder(s + 1)) > s + 1) {
            const char *name = s + 1;
            size_t n = (size_t)(end - name), i = given;
            if (isdigit((unsigned char)*name)) {
                size_t index = strtoul(name, NULL, 10);
                if (yyjson_is_arr(params) && index >= 1 && index <= given) {
                    i = index - 1;
                    if (!slot[i]) slot[i] = 1, seen++;
                    put(&text, s, n + 1);
                }
            } else if (yyjson_is_obj(params)) {
                size_t at, max;
                yyjson_val *k, *v;
                yyjson_obj_foreach(params, at, max, k, v) {
                    if (!yyjson_equals_strn(k, name, n)) continue;
                    if (!slot[i = at]) {
                        slot[i] = ++seen;
                        yyjson_mut_arr_append(values, yyjson_val_mut_copy(doc, v));
                    }
                    putf(&text, ":%zu", slot[i]);
                    break;
                }
            }
            if (i == given) {
                problem = "there is no value for one of the placeholders";
                break;
            }
            s = end;
            continue;
        }
        if (*s == '\'') puts_(&text, "\\u0027");
        else if (*s == '"') puts_(&text, "\\u0022");
        else put(&text, s, 1);
        s++;
    }
    if (!problem && seen != given) problem = "some bound values are not used by the filter";
    if (!problem && !b->oom) {
        puts_(b, "&$filter='");
        if (text.s) put_pct(b, text.s, text.n);
        puts_(b, "'");
        if (given) {
            char *raw = yyjson_is_arr(params) ? yyjson_val_write(params, YYJSON_WRITE_ESCAPE_UNICODE, NULL)
                                              : yyjson_mut_val_write(values, YYJSON_WRITE_ESCAPE_UNICODE, NULL);
            buf json = {0};
            if (raw) put_param_json(&json, raw);
            if (!raw || json.oom) b->oom = 1;
            else {
                puts_(b, "&$params='");
                put_pct(b, json.s, json.n);
                puts_(b, "'");
            }
            free(raw);
            free(json.s);
        }
    }
    b->oom |= text.oom;
    free(text.s);
    free(slot);
    yyjson_mut_doc_free(doc);
    return problem;
}

void put_entity(buf *b, const char *dataclass, const char *key, int bracket) {
    put_pct(b, dataclass, strlen(dataclass));
    puts_(b, bracket ? "[" : "(");
    buf esc = {0};
    for (const char *s = key; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (bracket && (c < 32 || c == 127 || strchr("'&\"()[]/\\", c))) putf(&esc, "\\u%04X", c);
        else put(&esc, s, 1);
    }
    if (esc.s) put_pct(b, esc.s, esc.n);
    b->oom |= esc.oom;
    free(esc.s);
    puts_(b, bracket ? "]" : ")");
}

int parse_date(const char *s, int *y, int *m, int *d) {
    int n = 0;
    size_t len = strlen(s);
    if (!(sscanf(s, "%4d!%4d!%5d%n", d, m, y, &n) == 3 && (size_t)n == len && isdigit((unsigned char)*s))) {
        s += strspn(s, "!");
        for (int i = 0; i < 10; i++)
            if (i == 4 || i == 7 ? s[i] != '-' : !isdigit((unsigned char)s[i])) return 0;
        sscanf(s, "%4d-%2d-%2d", y, m, d);
    }
    return *y > 0 && *y < 10000 && *m > 0 && *m < 13 && *d > 0 && *d < 32;
}

int check_response(int status, yyjson_val *body, buf *message, int64_t *code) {
    int http = status == 401 ? ORDA_AUTH : status == 402 ? ORDA_NO_LICENSE : ORDA_SERVER;
    yyjson_val *lists[2] = {yyjson_is_arr(body) ? body : NULL, yyjson_obj_get(body, "__ENTITIES")};
    size_t n = yyjson_is_arr(body) ? 0 : 1; /* first the body itself, unless it is a list */
    *code = 0;
    for (size_t l = 0; l < 3; l++) {
        yyjson_val *list = l ? lists[l - 1] : NULL;
        size_t count = l ? (yyjson_is_arr(list) ? yyjson_arr_size(list) : 0) : n;
        yyjson_val *item = l ? yyjson_arr_get_first(list) : body;
        for (size_t i = 0; i < count; i++, item = l ? unsafe_yyjson_get_next(item) : item) {
            yyjson_val *errors = yyjson_obj_get(item, "__ERROR"), *st = yyjson_obj_get(item, "__STATUS"), *e;
            yyjson_val *success = yyjson_obj_get(st, "success");
            int64_t state = yyjson_get_sint(yyjson_obj_get(st, "status"));
            size_t at, max, failed = yyjson_arr_size(errors);
            int stale = state == 2;
            if (!failed && (success ? yyjson_get_bool(success) : !yyjson_obj_get(st, "status"))) continue;
            yyjson_arr_foreach(errors, at, max, e) {
                const char *text = yyjson_get_str(yyjson_obj_get(e, "message"));
                int64_t c = yyjson_get_sint(yyjson_obj_get(e, "errCode"));
                if (at) puts_(message, "; ");
                else *code = c;
                puts_(message, text ? text : "4D error");
                stale |= c == 1263;
            }
            if (!failed) {
                const char *text = yyjson_get_str(yyjson_obj_get(st, "statusText"));
                puts_(message, text ? text : "4D error");
            }
            return stale ? ORDA_STALE : state == 3 ? ORDA_LOCKED : http;
        }
    }
    if (status == 200) return ORDA_OK;
    putf(message, "HTTP %d from 4D", status);
    return http;
}
