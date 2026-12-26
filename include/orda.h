/* ORDA for C: query and update a 4D datastore over REST. Unofficial; not affiliated with 4D.
 *
 *     orda *db;
 *     orda_stmt *st;
 *     int rc = orda_open(&(orda_options){ .url = "https://host", .session = "4d-session",
 *                        .credentials = "{\"name\":\"Henry\",\"password\":\"...\"}" }, &db);
 *     if (!rc) rc = orda_prepare(db, "Employee", "salary > :min", "ID, lastName", "lastName", &st);
 *     if (!rc) {
 *         orda_bind_int64(st, "min", 20000);
 *         while ((rc = orda_step(st)) == ORDA_ROW)
 *             puts(orda_text(orda_current(st), "lastName"));
 *         orda_finalize(st);
 *     }
 *     if (rc != ORDA_DONE) fprintf(stderr, "%s\n", orda_errmsg(db));
 *     orda_close(db);
 *
 * Text is UTF-8. "JSON" parameters are JSON text; NULL means none. Text returned through a char ** belongs to you:
 * free it with orda_free(). Everything else belongs to its object. On failure, output pointers are set to NULL, so
 * that every free, finalize, release and close function can be called regardless.
 *
 * Use a handle, and what was made from it, from one thread at a time. Call curl_global_init() at start-up if your
 * program has several threads.
 */
#ifndef ORDA_H
#define ORDA_H

#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct orda orda;
typedef struct orda_stmt orda_stmt;
typedef struct orda_row orda_row;
typedef struct orda_sel orda_sel;

enum {
    ORDA_OK = 0,
    ORDA_MISUSE = 1,     /* the call was wrong; nothing was sent */
    ORDA_NOMEM = 2,
    ORDA_NETWORK = 3,    /* no usable response: a write may or may not have been applied */
    ORDA_SERVER = 4,     /* 4D reported a failure without a code of its own here */
    ORDA_AUTH = 5,       /* 401: guest session, expired session, or missing privilege */
    ORDA_NO_LICENSE = 6, /* 402: no free session or licence on the server */
    ORDA_STALE = 7,      /* someone else saved the entity first */
    ORDA_LOCKED = 8,     /* the entity is locked by another session or process */
    ORDA_ROW = 100,      /* orda_step: a row is ready */
    ORDA_DONE = 101      /* orda_step: there are no more rows */
};

/* ---- connection */

typedef struct {
    const char *url;         /* such as "https://host:443" */
    const char *credentials; /* JSON: the argument for the login function. NULL: do not log in */
    const char *login;       /* exposed datastore function; NULL: "authentify". "directory": the deprecated
                                $directory/login, with "username" and "password" in the credentials */
    const char *session;     /* path beside which to keep the session, one file per server and login, so that
                                processes share one licence. Login then happens at the first request that needs it.
                                NULL: log in now. Not available on Windows */
    const char *ca_file;     /* NULL: the system's certificates */
    long timeout_ms;         /* for a whole request; 0: 30 seconds. Raise it to transfer large files */
} orda_options;

int orda_open(const orda_options *options, orda **db); /* gives a handle even on failure, for orda_errmsg */
void orda_close(orda *db); /* the server session stays open, for reuse, until it times out */
int orda_logout(orda *db); /* ends the server session. Undocumented by 4D */

const char *orda_errmsg(const orda *db);
int orda_http_status(const orda *db);     /* of the last failure, or 0 */
int64_t orda_server_code(const orda *db); /* 4D's error code of the last failure, or 0 */
const char *orda_last_error_json(const orda *db); /* the response behind the last failure, or NULL */
/* What the login function returned, as JSON; NULL if a stored session was used. 4D has no standard "wrong password"
 * reply: check this, or expect ORDA_AUTH from the first read. */
const char *orda_login_result(const orda *db);
void orda_free(void *text);

/* ---- queries. where uses 4D's query syntax. where, columns and order may be NULL */

int orda_prepare(orda *db, const char *dataclass, const char *where, const char *columns, const char *order, orda_stmt **st);
/* name: "min" for :min, or "1" for :1. Values stay bound after orda_reset. */
int orda_bind_int64(orda_stmt *st, const char *name, int64_t value);
int orda_bind_double(orda_stmt *st, const char *name, double value);
int orda_bind_bool(orda_stmt *st, const char *name, int value);
int orda_bind_text(orda_stmt *st, const char *name, const char *value);
int orda_bind_date(orda_stmt *st, const char *name, int year, int month, int day);
int orda_bind_json(orda_stmt *st, const char *name, const char *json);
void orda_limit(orda_stmt *st, int64_t limit, int64_t offset); /* limit 0: none */
void orda_page(orda_stmt *st, int entities_per_request);       /* 100 by default */
int orda_step(orda_stmt *st);                                  /* ORDA_ROW, ORDA_DONE, or an error */
int64_t orda_count(const orda_stmt *st);                       /* all matches, whatever the limit; -1 before orda_step */
const orda_row *orda_current(const orda_stmt *st);             /* valid until the next step, reset or finalize */
void orda_reset(orda_stmt *st);
void orda_finalize(orda_stmt *st); /* also releases the result on the server */

/* ---- rows */

typedef enum {
    ORDA_NULL,
    ORDA_BOOL,
    ORDA_INT,
    ORDA_DOUBLE,
    ORDA_TEXT,
    ORDA_DATE,     /* text: YYYY-MM-DD */
    ORDA_REF,      /* an N->1 relation that was not fetched; text: the related key */
    ORDA_DEFERRED, /* an image, BLOB or 1->N relation left on the server; text: its URI, for orda_download */
    ORDA_JSON      /* an object, fetched related entities, or an integer too large for int64_t */
} orda_type;

int orda_columns(const orda_row *row);
const char *orda_column_name(const orda_row *row, int index);
orda_type orda_column_type(const orda_row *row, const char *column); /* ORDA_NULL if there is no such column */
int64_t orda_int64(const orda_row *row, const char *column);         /* also for ORDA_BOOL; 0 if not a number */
double orda_double(const orda_row *row, const char *column);
const char *orda_text(const orda_row *row, const char *column); /* for every type; NULL if null */
const char *orda_key(const orda_row *row);
int64_t orda_stamp(const orda_row *row);
const char *orda_dataclass(const orda_row *row);
void orda_free_row(orda_row *row); /* only for rows received through an orda_row ** */

/* ---- single entities. values: a JSON object. Dates: "YYYY-MM-DD". Relations: {"__KEY": "42"} */

int orda_get(orda *db, const char *dataclass, const char *key, const char *columns, orda_row **row);
int orda_insert(orda *db, const char *dataclass, const char *values, orda_row **saved); /* saved may be NULL */
int orda_update(orda *db, const orda_row *row, const char *values, orda_row **saved);   /* ORDA_STALE if it changed */
int orda_delete(orda *db, const orda_row *row);
int orda_lock(orda *db, const orda_row *row); /* until orda_unlock or the end of the session */
int orda_unlock(orda *db, const orda_row *row);

/* ---- many entities */

/* changes: a JSON array of values; those with "__KEY" and "__STAMP" are updates. If atomic, all or none are saved.
 * Otherwise an error does not mean that nothing was saved. result (may be NULL): 4D's reply, as JSON. */
int orda_save_many(orda *db, const char *dataclass, const char *changes, int atomic, char **result);
int orda_delete_where(orda *db, const char *dataclass, const char *where, const char *params); /* where: not empty */
/* function: sum, average, min, max or count. params: a JSON array for :1, or an object for :name. */
int orda_compute(orda *db, const char *dataclass, const char *attribute, const char *function, const char *where,
                 const char *params, char **result);
int orda_distinct(orda *db, const char *dataclass, const char *attribute, const char *where, const char *params,
                  int64_t limit, char **result);
int orda_explain(orda *db, const char *dataclass, const char *where, const char *params, char **result);
int orda_catalog(orda *db, char **result);

/* ---- selections: results held on the server, to be read, narrowed, sorted and combined many times.
 * Each function makes a new one and leaves its arguments as they were. */

typedef enum { ORDA_INTERSECTION, ORDA_UNION, ORDA_DIFFERENCE } orda_set_operator;

int orda_select(orda *db, const char *dataclass, const char *where, const char *params, const char *order, orda_sel **sel);
int orda_sel_filter(const orda_sel *sel, const char *where, const char *params, orda_sel **out);
int orda_sel_order(const orda_sel *sel, const char *order, orda_sel **out);
int orda_sel_clean(const orda_sel *sel, orda_sel **out); /* without the entities deleted since */
int orda_sel_combine(const orda_sel *a, orda_set_operator op, const orda_sel *b, orda_sel **out);
int orda_sel_intersects(const orda_sel *a, const orda_sel *b, int *yes);
int64_t orda_sel_count(const orda_sel *sel); /* when it was made, including entities deleted since */
const char *orda_sel_id(const orda_sel *sel);
int orda_sel_rows(const orda_sel *sel, const char *columns, orda_stmt **st); /* finalize st before releasing sel */
void orda_sel_release(orda_sel *sel);

/* ---- files, from the current position of f. Values for image and BLOB attributes */

int orda_upload(orda *db, FILE *f, int is_image, char **value); /* value: JSON to use in orda_insert or orda_update */
int orda_download(orda *db, const char *uri, FILE *f);          /* writes nothing if 4D reports an error */

/* ---- exposed 4D functions. args: a JSON array. result: JSON; may be NULL */

int orda_call(orda *db, const char *function, const char *args, char **result); /* "fn", or "Class.fn" */
int orda_call_row(orda *db, const orda_row *row, const char *function, const char *args, char **result);
int orda_call_sel(const orda_sel *sel, const char *function, const char *args, char **result);
int orda_call_singleton(orda *db, const char *singleton, const char *function, const char *args, char **result);

#ifdef __cplusplus
}
#endif
#endif
