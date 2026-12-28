#include "../include/orda.h"
#include "session.h"
#include "wire.h"
#include <curl/curl.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

struct orda {
    CURL *curl;
    char *base, *login, *ca_file;
    long timeout_ms;
    yyjson_doc *credentials;
    int has_session;
    session_file session;
    char *cookies, *saved; /* "name=value; name=value", as sent to the server */
    char **locks;
    size_t nlocks;
    yyjson_doc *catalog;
    int old_release;
    char *login_result;
    buf message;
    char *error_json;
    int status;
    int64_t code;
};

/* ---- errors */

static int fail(orda *db, int rc, const char *text) {
    db->message.n = 0;
    db->status = 0;
    db->code = 0;
    free(db->error_json);
    db->error_json = NULL;
    puts_(&db->message, text);
    return rc;
}
static int misuse(orda *db, const char *text) { return fail(db, ORDA_MISUSE, text); }
static int nomem(orda *db) { return fail(db, ORDA_NOMEM, "out of memory"); }

const char *orda_errmsg(const orda *db) { return !db || db->message.oom ? "out of memory" : db->message.s ? db->message.s : ""; }
int orda_http_status(const orda *db) { return db->status; }
int64_t orda_server_code(const orda *db) { return db->code; }
const char *orda_last_error_json(const orda *db) { return db->error_json; }
const char *orda_login_result(const orda *db) { return db->login_result; }
void orda_free(void *text) { free(text); }

/* ---- transport */

typedef struct {
    int post;
    const char *path, *query; /* query: "&a=b&c=d", or NULL */
    const char *body;         /* JSON */
    FILE *file;               /* raw upload */
    long long size;
    FILE *sink;               /* where a successful raw reply goes */
    int no_renew;             /* do not log in on a 401; do not save the session */
    int harmless;             /* a POST that may be sent twice */
    struct curl_slist *headers;
} request;

typedef struct {
    CURL *curl;
    buf data, cookies;
    FILE *sink, *file;
    long start; /* of the upload in file */
} reply;

static size_t on_header(char *line, size_t one, size_t n, void *to) {
    reply *r = to;
    static const char name[] = "set-cookie:";
    (void)one;
    if (n > sizeof name && curl_strnequal(line, name, sizeof name - 1)) {
        size_t start = sizeof name - 1, end = start;
        while (start < n && line[start] == ' ') start++;
        for (end = start; end < n && !strchr(";\r\n", line[end]); end++) {}
        put(&r->cookies, line + start, end - start);
        puts_(&r->cookies, "\n");
    }
    return n;
}

static size_t on_data(char *data, size_t one, size_t n, void *to) {
    reply *r = to;
    long status = 0;
    (void)one;
    curl_easy_getinfo(r->curl, CURLINFO_RESPONSE_CODE, &status);
    if (r->sink && status == 200) return fwrite(data, 1, n, r->sink);
    put(&r->data, data, n);
    return r->data.oom ? 0 : n;
}

/* curl asks for this if it has to send an upload again on a new connection. */
static int on_seek(void *to, curl_off_t offset, int origin) {
    reply *r = to;
    return origin == SEEK_SET && !fseek(r->file, r->start + (long)offset, SEEK_SET) ? CURL_SEEKFUNC_OK : CURL_SEEKFUNC_FAIL;
}

/* Replace or add "name=value" in a cookie header. */
static char *merge_cookie(char *old, const char *pair, size_t n) {
    const char *eq = memchr(pair, '=', n);
    if (!eq) return old;
    size_t name = (size_t)(eq - pair) + 1;
    buf b = {0};
    put(&b, "", 0);
    for (const char *s = old ? old : ""; *s;) {
        size_t len = strcspn(s, ";");
        if (len < name || strncmp(s, pair, name)) {
            if (b.n) puts_(&b, "; ");
            put(&b, s, len);
        }
        s += len;
        s += strspn(s, "; ");
    }
    if (b.n) puts_(&b, "; ");
    put(&b, pair, n);
    if (b.oom) {
        free(b.s);
        return old;
    }
    free(old);
    return b.s;
}

static int send_once(orda *db, const request *q, int *status, yyjson_doc **doc) {
    buf url = {0}, cookie = {0};
    puts_(&url, db->base);
    puts_(&url, q->path);
    if (q->query && *q->query) {
        puts_(&url, "?");
        puts_(&url, q->query + 1);
    }
    reply r = {.curl = db->curl, .sink = q->sink, .file = q->file, .start = q->file ? ftell(q->file) : 0};
    struct curl_slist *headers = NULL, *h;
    int rc = ORDA_OK;
    *doc = NULL;
    for (h = q->headers; h; h = h->next) headers = curl_slist_append(headers, h->data);
    headers = curl_slist_append(headers, "Expect:");
    headers = curl_slist_append(headers, q->file ? "Content-Type: application/octet-stream" : "Content-Type: application/json");
    if (db->cookies) {
        puts_(&cookie, "Cookie: ");
        puts_(&cookie, db->cookies);
        if (!cookie.oom) headers = curl_slist_append(headers, cookie.s);
    }
    if (url.oom || cookie.oom || !headers) {
        rc = nomem(db);
        goto done;
    }
    CURL *c = db->curl;
    curl_easy_reset(c); /* keeps the open connection */
    curl_easy_setopt(c, CURLOPT_URL, url.s);
    /* When a kept-alive connection turns out to be dead, curl sends the request again by itself, even a POST.
     * Only a new connection prevents that. */
    curl_easy_setopt(c, CURLOPT_FRESH_CONNECT, (q->post || q->file) && !q->harmless ? 1L : 0L);
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT_MS, db->timeout_ms);
    curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, on_header);
    curl_easy_setopt(c, CURLOPT_HEADERDATA, &r);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, on_data);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &r);
    if (db->ca_file) curl_easy_setopt(c, CURLOPT_CAINFO, db->ca_file);
    if (q->file) {
        curl_easy_setopt(c, CURLOPT_UPLOAD, 1L);
        curl_easy_setopt(c, CURLOPT_CUSTOMREQUEST, "POST");
        curl_easy_setopt(c, CURLOPT_READFUNCTION, (curl_read_callback)fread);
        curl_easy_setopt(c, CURLOPT_READDATA, q->file);
        curl_easy_setopt(c, CURLOPT_SEEKFUNCTION, on_seek);
        curl_easy_setopt(c, CURLOPT_SEEKDATA, &r);
        curl_easy_setopt(c, CURLOPT_INFILESIZE_LARGE, (curl_off_t)q->size);
    } else if (q->post) {
        curl_easy_setopt(c, CURLOPT_POST, 1L);
        curl_easy_setopt(c, CURLOPT_POSTFIELDS, q->body ? q->body : "");
    }
    CURLcode cc = curl_easy_perform(c);
    if (cc != CURLE_OK) {
        buf m = {0};
        puts_(&m, q->path);
        puts_(&m, ": ");
        puts_(&m, curl_easy_strerror(cc));
        rc = cc == CURLE_OUT_OF_MEMORY || m.oom ? nomem(db) : fail(db, ORDA_NETWORK, m.s);
        free(m.s);
        goto done;
    }
    long code = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
    *status = (int)code;
    for (char *s = r.cookies.s; s && *s;) {
        size_t n = strcspn(s, "\n");
        db->cookies = merge_cookie(db->cookies, s, n);
        s += n + 1;
    }
    if (r.data.s) *doc = yyjson_read(r.data.s, r.data.n, YYJSON_READ_BIGNUM_AS_RAW); /* NULL if it is not JSON */
done:
    curl_slist_free_all(headers);
    free(url.s);
    free(cookie.s);
    free(r.data.s);
    free(r.cookies.s);
    return rc;
}

static int differ(const char *a, const char *b) { return strcmp(a ? a : "", b ? b : "") != 0; }
static void set(char **to, char *value) {
    free(*to);
    *to = value;
}

static int log_in(orda *db);

/* One attempt. used: receives a copy of the cookies that were sent. */
static int attempt(orda *db, const request *q, long long start, char **used, int *status, yyjson_doc **doc) {
    yyjson_doc_free(*doc);
    *doc = NULL;
    set(used, copy(db->cookies));
    if (q->file && fseek(q->file, (long)start, SEEK_SET)) return misuse(db, "cannot rewind the file to upload");
    int rc = send_once(db, q, status, doc);
    /* Save a session only after a request that a guest could not have made. A 401 hands out a guest cookie, and
     * $catalog answers guests too; neither proves that the login worked. */
    if (!rc && *status == 200 && db->has_session && !q->no_renew && strncmp(q->path, "$catalog/$", 10) &&
        db->cookies && differ(db->cookies, db->saved)) {
        session_save(&db->session, db->cookies);
        set(&db->saved, copy(db->cookies));
    }
    return rc;
}

/* The reply may be NULL if it was empty or not JSON. */
static int perform(orda *db, const request *q, yyjson_doc **out) {
    int status = 0, rc;
    yyjson_doc *doc = NULL;
    char *used = NULL;
    long long start = q->file ? ftell(q->file) : 0;
    if (start < 0) return misuse(db, "the file to upload must be seekable");
    rc = attempt(db, q, start, &used, &status, &doc);
    if (!rc && status == 401 && !q->no_renew && db->credentials) {
        if (db->nlocks) {
            while (db->nlocks) free(db->locks[--db->nlocks]);
            rc = fail(db, ORDA_AUTH, "the 4D session ended and its record locks are gone");
            db->status = 401;
            goto done;
        }
        int lock = db->has_session ? session_lock(&db->session) : -1;
        if (db->has_session) {
            /* Another process may have just opened a session: try it before opening another. */
            char *shared = session_load(&db->session);
            if (shared && differ(shared, used)) {
                set(&db->saved, copy(shared));
                set(&db->cookies, shared);
                rc = attempt(db, q, start, &used, &status, &doc);
            } else free(shared);
        }
        if (!rc && status == 401) {
            rc = log_in(db);
            set(&db->saved, NULL);
            if (!rc) rc = attempt(db, q, start, &used, &status, &doc);
        }
        session_unlock(lock);
    }
    if (!rc) {
        buf m = {0};
        int64_t code;
        rc = check_response(status, yyjson_doc_get_root(doc), &m, &code);
        if (rc) {
            fail(db, rc, m.s ? m.s : "4D error");
            db->status = status;
            db->code = code;
            db->error_json = doc ? yyjson_write(doc, 0, NULL) : NULL;
        }
        free(m.s);
    }
done:
    free(used);
    if (!rc && out) *out = doc;
    else yyjson_doc_free(doc);
    return rc;
}

/* Build and send; takes over path and query. */
static int run(orda *db, int post, buf *path, buf *query, const char *body, yyjson_doc **out) {
    int rc = path->oom || (query && query->oom)
                 ? nomem(db)
                 : perform(db, &(request){.post = post, .path = path->s, .query = query ? query->s : NULL, .body = body}, out);
    free(path->s);
    if (query) free(query->s);
    return rc;
}

/* The JSON text of a reply, without a {"result": ...} around it. Takes over doc. */
static int give(orda *db, yyjson_doc *doc, char **result) {
    int rc = ORDA_OK;
    if (result) {
        yyjson_val *v = yyjson_doc_get_root(doc), *inner = yyjson_obj_get(v, "result");
        if (inner && yyjson_obj_size(v) == 1) v = inner;
        *result = v ? yyjson_val_write(v, 0, NULL) : copy("null");
        if (!*result) rc = nomem(db);
    }
    yyjson_doc_free(doc);
    return rc;
}

static int log_in(orda *db) {
    yyjson_val *credentials = yyjson_doc_get_root(db->credentials);
    yyjson_doc *doc = NULL;
    buf path = {0}, body = {0};
    request q = {.post = 1, .no_renew = 1};
    if (!strcmp(db->login, "directory")) {
        const char *user = yyjson_get_str(yyjson_obj_get(credentials, "username"));
        const char *pass = yyjson_get_str(yyjson_obj_get(credentials, "password"));
        puts_(&path, "$directory/login");
        puts_(&body, "username-4D: ");
        puts_(&body, user ? user : "");
        if (!body.oom && !strpbrk(body.s, "\r\n")) q.headers = curl_slist_append(q.headers, body.s);
        body.n = 0;
        puts_(&body, "password-4D: ");
        puts_(&body, pass ? pass : "");
        if (!body.oom && !strpbrk(body.s, "\r\n")) q.headers = curl_slist_append(q.headers, body.s);
        q.body = "";
    } else {
        puts_(&path, "$catalog/");
        if (!put_name(&path, db->login)) {
            free(path.s);
            return misuse(db, "invalid login function");
        }
        puts_(&body, "[");
        put_json(&body, credentials);
        puts_(&body, "]");
        q.body = body.s;
    }
    q.path = path.s;
    int rc = path.oom || body.oom ? nomem(db) : perform(db, &q, &doc);
    curl_slist_free_all(q.headers);
    free(path.s);
    free(body.s);
    set(&db->login_result, NULL);
    return rc ? rc : give(db, doc, &db->login_result);
}

/* ---- connection */

static int by_key(const void *a, const void *b) {
    return strcmp(yyjson_get_str(*(yyjson_val *const *)a), yyjson_get_str(*(yyjson_val *const *)b));
}

/* The same credentials must give the same session, whatever the order of their fields. */
static void put_sorted(buf *b, yyjson_val *v) {
    size_t n = yyjson_get_len(v), i, max;
    yyjson_val *k, *x;
    if (yyjson_is_arr(v)) {
        puts_(b, "[");
        yyjson_arr_foreach(v, i, max, x) {
            put_sorted(b, x);
            puts_(b, ",");
        }
        puts_(b, "]");
    } else if (yyjson_is_obj(v)) {
        yyjson_val **keys = calloc(n + 1, sizeof *keys);
        if (!keys) {
            b->oom = 1;
            return;
        }
        yyjson_obj_foreach(v, i, max, k, x) keys[i] = k;
        qsort(keys, n, sizeof *keys, by_key);
        puts_(b, "{");
        for (i = 0; i < n; i++) {
            put_json(b, keys[i]);
            puts_(b, ":");
            put_sorted(b, yyjson_obj_iter_get_val(keys[i]));
            puts_(b, ",");
        }
        puts_(b, "}");
        free(keys);
    } else put_json(b, v);
}

int orda_open(const orda_options *o, orda **out) {
    orda *db = *out = calloc(1, sizeof *db);
    if (!db) return ORDA_NOMEM;
    const char *host = !o || !o->url ? NULL : !strncmp(o->url, "https://", 8) ? o->url + 8 : !strncmp(o->url, "http://", 7) ? o->url + 7 : NULL;
    if (!host || !*host || strpbrk(host, "@?#")) return misuse(db, "the URL must look like https://host:port, without credentials in it");
    size_t n = strlen(o->url);
    while (o->url[n - 1] == '/') n--;
    buf base = {0};
    put(&base, o->url, n);
    puts_(&base, "/rest/");
    db->base = base.s;
    db->login = copy(o->login ? o->login : "authentify");
    db->ca_file = copy(o->ca_file);
    db->timeout_ms = o->timeout_ms > 0 ? o->timeout_ms : 30000;
    db->curl = curl_easy_init();
    if (base.oom || !db->login || !db->curl || (o->ca_file && !db->ca_file)) return nomem(db);
    if (o->credentials) {
        db->credentials = yyjson_read(o->credentials, strlen(o->credentials), 0);
        if (!db->credentials) return misuse(db, "the credentials are not valid JSON");
    }
    if (!o->session) return db->credentials ? log_in(db) : ORDA_OK;
    buf identity = {0};
    puts_(&identity, db->base);
    puts_(&identity, " ");
    puts_(&identity, db->login);
    puts_(&identity, " ");
    if (db->credentials) put_sorted(&identity, yyjson_doc_get_root(db->credentials));
    errno = 0;
    db->has_session = !identity.oom && session_open(&db->session, o->session, identity.s);
    free(identity.s);
    if (!db->has_session) {
        buf m = {0};
        puts_(&m, "cannot use session files at ");
        puts_(&m, o->session);
        puts_(&m, ": ");
        puts_(&m, strerror(errno));
        fail(db, ORDA_MISUSE, m.s ? m.s : "");
        free(m.s);
        return ORDA_MISUSE;
    }
    db->saved = session_load(&db->session);
    db->cookies = copy(db->saved);
    return ORDA_OK;
}

void orda_close(orda *db) {
    if (!db) return;
    if (db->curl) curl_easy_cleanup(db->curl);
    while (db->nlocks) free(db->locks[--db->nlocks]);
    free(db->locks);
    session_free(&db->session);
    yyjson_doc_free(db->credentials);
    yyjson_doc_free(db->catalog);
    free(db->base), free(db->login), free(db->ca_file), free(db->cookies), free(db->saved);
    free(db->login_result), free(db->message.s), free(db->error_json);
    free(db);
}

int orda_logout(orda *db) {
    int rc = perform(db, &(request){.post = 1, .path = "$infos", .no_renew = 1}, NULL);
    set(&db->cookies, NULL);
    set(&db->saved, NULL);
    if (db->has_session) session_clear(&db->session);
    return rc;
}

/* ---- schema */

static int load_catalog(orda *db) {
    if (db->catalog) return ORDA_OK;
    int rc = perform(db, &(request){.path = "$catalog/$all"}, &db->catalog);
    return rc ? rc : db->catalog ? ORDA_OK : fail(db, ORDA_NETWORK, "the server did not return a catalog");
}

static yyjson_val *named(yyjson_val *list, const char *name, size_t n) {
    size_t i, max;
    yyjson_val *x;
    yyjson_arr_foreach(list, i, max, x) if (yyjson_equals_strn(yyjson_obj_get(x, "name"), name, n)) return x;
    return NULL;
}

/* Follow relations along a dotted path. NULL if unknown. */
static yyjson_val *find_attribute(orda *db, const char *dataclass, const char *path) {
    static const char suffix[] = "Selection";
    size_t len = strlen(dataclass);
    for (;;) {
        yyjson_val *dc = named(yyjson_obj_get(yyjson_doc_get_root(db->catalog), "dataClasses"), dataclass, len);
        size_t n = strcspn(path, ".");
        yyjson_val *a = named(yyjson_obj_get(dc, "attributes"), path, n), *type = yyjson_obj_get(a, "type");
        if (!a || !path[n]) return a;
        path += n + 1;
        dataclass = yyjson_get_str(type);
        len = yyjson_get_len(type);
        if (!dataclass) return NULL;
        if (len > sizeof suffix - 1 && !strcmp(dataclass + len - (sizeof suffix - 1), suffix)) len -= sizeof suffix - 1;
    }
}
static int attribute_is(yyjson_val *a, const char *property, const char *value) { return yyjson_equals_str(yyjson_obj_get(a, property), value); }

int orda_catalog(orda *db, char **result) {
    *result = NULL;
    int rc = load_catalog(db);
    if (!rc && !(*result = yyjson_write(db->catalog, 0, NULL))) rc = nomem(db);
    return rc;
}

static int entity_path(orda *db, buf *b, const char *dataclass, const char *key) {
    buf check = {0};
    int ok = put_name(&check, dataclass);
    free(check.s);
    if (!ok || !key || !*key) return misuse(db, "a dataclass and a key are needed");
    int rc = load_catalog(db);
    if (rc) return rc;
    yyjson_val *p = yyjson_obj_get(yyjson_doc_get_root(db->catalog), "properties");
    put_entity(b, dataclass, key, yyjson_get_bool(yyjson_obj_get(p, "supportJSONEntityKey")));
    return ORDA_OK;
}

/* ---- rows */

typedef struct {
    char *name, *text;
    orda_type type;
    int64_t i;
    double d;
} column;

struct orda_row {
    char *dataclass, *key;
    int64_t stamp;
    int n;
    column *columns;
};

void orda_free_row(orda_row *r) {
    if (!r) return;
    for (int i = 0; i < r->n; i++) free(r->columns[i].name), free(r->columns[i].text);
    free(r->columns), free(r->dataclass), free(r->key), free(r);
}

static const column *get_column(const orda_row *r, const char *name) {
    static const column none = {.type = ORDA_NULL};
    for (int i = 0; r && i < r->n; i++)
        if (!strcmp(r->columns[i].name, name)) return &r->columns[i];
    return &none;
}
int orda_columns(const orda_row *r) { return r->n; }
const char *orda_column_name(const orda_row *r, int i) { return i >= 0 && i < r->n ? r->columns[i].name : NULL; }
orda_type orda_column_type(const orda_row *r, const char *c) { return get_column(r, c)->type; }
int64_t orda_int64(const orda_row *r, const char *c) { return get_column(r, c)->i; }
double orda_double(const orda_row *r, const char *c) { return get_column(r, c)->d; }
const char *orda_text(const orda_row *r, const char *c) { return get_column(r, c)->text; }
const char *orda_key(const orda_row *r) { return r->key; }
int64_t orda_stamp(const orda_row *r) { return r->stamp; }
const char *orda_dataclass(const orda_row *r) { return r->dataclass; }

static char *text_of(yyjson_val *v) {
    return yyjson_is_str(v) ? copyn(yyjson_get_str(v), yyjson_get_len(v)) : yyjson_val_write(v, 0, NULL);
}
static char *iso_date(yyjson_val *v) { /* NULL for a null date */
    int y, m, d;
    char text[16];
    if (!yyjson_is_str(v) || !parse_date(yyjson_get_str(v), &y, &m, &d)) return NULL;
    snprintf(text, sizeof text, "%04d-%02d-%02d", y % 10000, m % 100, d % 100);
    return copy(text);
}

static void decode(column *c, yyjson_val *a, yyjson_val *v) {
    yyjson_val *deferred = yyjson_obj_get(v, "__deferred"), *x;
    if (!v || yyjson_is_null(v)) return;
    c->type = ORDA_JSON;
    if (yyjson_is_bool(v)) {
        c->type = ORDA_BOOL;
        c->d = (double)(c->i = yyjson_get_bool(v));
    } else if (yyjson_is_num(v)) {
        c->d = yyjson_get_num(v);
        if (yyjson_is_real(v) || attribute_is(a, "type", "number")) {
            c->type = ORDA_DOUBLE;
            c->i = c->d > -9.2e18 && c->d < 9.2e18 ? (int64_t)c->d : 0;
        } else if (yyjson_is_sint(v) || yyjson_get_uint(v) <= INT64_MAX) {
            c->type = ORDA_INT;
            c->i = yyjson_get_sint(v);
        } /* else it does not fit: the text keeps every digit */
    } else if (yyjson_is_str(v)) {
        c->type = ORDA_TEXT;
        if (attribute_is(a, "type", "date")) {
            c->text = iso_date(v);
            c->type = c->text ? ORDA_DATE : ORDA_NULL;
            return;
        }
    } else if (deferred && (x = yyjson_obj_get(deferred, "__KEY"))) {
        c->type = ORDA_REF;
        v = x;
    } else if (deferred && (x = yyjson_obj_get(deferred, "uri"))) {
        c->type = ORDA_DEFERRED;
        v = x;
    }
    c->text = text_of(v);
}

/* The value at a path; going through a 1->N relation gives a list. */
typedef struct {
    yyjson_val *a, *one;
    int many;
    buf list;
} found;

static void look(found *f, yyjson_val *v, const char *path) {
    yyjson_val *entities = yyjson_obj_get(v, "__ENTITIES"), *e;
    size_t i, max, n;
    if (!*path) {
        f->one = v;
        if (f->many) {
            char *date = attribute_is(f->a, "type", "date") ? iso_date(v) : NULL;
            puts_(&f->list, f->list.n ? "," : "[");
            if (date) puts_(&f->list, "\""), puts_(&f->list, date), puts_(&f->list, "\"");
            else if (!v || attribute_is(f->a, "type", "date")) puts_(&f->list, "null");
            else put_json(&f->list, v);
            free(date);
        }
    } else if (yyjson_is_arr(entities)) {
        f->many = 1;
        yyjson_arr_foreach(entities, i, max, e) if (yyjson_is_obj(e)) look(f, e, path);
    } else {
        n = strcspn(path, ".");
        look(f, yyjson_obj_getn(v, path, n), path + n + (path[n] == '.'));
    }
}

static int add_column(orda *db, orda_row *r, yyjson_val *raw, const char *name, size_t n) {
    column c = {.name = copyn(name, n)}, *grown = realloc(r->columns, (size_t)(r->n + 1) * sizeof c);
    if (grown) r->columns = grown;
    if (!grown || !c.name) {
        free(c.name);
        return 0;
    }
    found f = {.a = find_attribute(db, r->dataclass, c.name)};
    look(&f, raw, c.name);
    if (f.many) {
        puts_(&f.list, f.list.n ? "]" : "[]");
        c.type = ORDA_JSON;
        c.text = f.list.s;
    } else decode(&c, f.a, f.one);
    r->columns[r->n++] = c;
    return !f.list.oom && (c.text || c.type == ORDA_NULL);
}

/* columns: the text given by the caller, already checked. */
static int make_row(orda *db, const char *dataclass, yyjson_val *raw, const char *columns, orda_row **out) {
    int rc = load_catalog(db), star = 0, named_any = 0, ok;
    if (rc) return rc;
    if (!yyjson_is_obj(raw)) return fail(db, ORDA_NETWORK, "the server did not return an entity");
    yyjson_val *key = yyjson_obj_get(raw, "__KEY"), *k, *v;
    size_t i, max;
    orda_row *r = calloc(1, sizeof *r);
    if (!r) return nomem(db);
    r->dataclass = copy(dataclass);
    r->key = key ? text_of(key) : copy("");
    r->stamp = yyjson_get_sint(yyjson_obj_get(raw, "__STAMP"));
    ok = r->dataclass && r->key;
    for (const char *s = columns; ok && s && *(s += strspn(s, " ,")); s += strcspn(s, " ,")) {
        size_t n = strcspn(s, " ,");
        named_any = 1;
        if (s[n - 1] == '*') star = 1;
        else ok = add_column(db, r, raw, s, n);
    }
    if (ok && (star || !named_any)) {
        yyjson_obj_foreach(raw, i, max, k, v) {
            const char *name = yyjson_get_str(k);
            int known = !strncmp(name, "__", 2) || !strcmp(name, "uri");
            for (int c = 0; c < r->n; c++) known |= !strcmp(r->columns[c].name, name);
            if (!known) ok = ok && add_column(db, r, raw, name, yyjson_get_len(k));
        }
    }
    if (!ok) {
        orda_free_row(r);
        return nomem(db);
    }
    *out = r;
    return ORDA_OK;
}

/* ---- entity sets */

static char *set_id(yyjson_val *body) {
    const char *uri = yyjson_get_str(yyjson_obj_get(body, "__ENTITYSET"));
    if (!uri) return NULL;
    size_t end = strcspn(uri, "?"), start;
    while (end && uri[end - 1] == '/') end--;
    for (start = end; start && uri[start - 1] != '/'; start--) {}
    return end > start ? copyn(uri + start, end - start) : NULL;
}

/* Cleanup only: a set that is not released expires by itself. Keeps the last error as it was. */
static void release_set(orda *db, const char *dataclass, const char *id) {
    buf message = db->message, path = {0}, body = {0};
    char *json = db->error_json;
    int status = db->status, rc = ORDA_SERVER;
    int64_t code = db->code;
    db->message = (buf){0};
    db->error_json = NULL;
    put_pct(&path, dataclass, strlen(dataclass));
    puts_(&path, "/$entityset/");
    size_t stem = path.n;
    if (!db->old_release) {
        puts_(&path, "$release");
        puts_(&body, "[\"");
        puts_(&body, id);
        puts_(&body, "\"]");
        if (!path.oom && !body.oom) rc = perform(db, &(request){.post = 1, .path = path.s, .body = body.s, .no_renew = 1, .harmless = 1}, NULL);
        if (rc == ORDA_SERVER) db->old_release = 1; /* $release was added in 4D 21 R4 */
    }
    if (db->old_release && !path.oom) {
        path.n = stem;
        puts_(&path, id);
        if (!path.oom) perform(db, &(request){.path = path.s, .query = "&$method=release", .no_renew = 1}, NULL);
    }
    free(path.s), free(body.s), free(db->message.s), free(db->error_json);
    db->message = message;
    db->error_json = json;
    db->status = status;
    db->code = code;
}

/* ---- statements */

struct orda_stmt {
    orda *db;
    char *dataclass, *where, *columns, *order, *attrs;
    char *source;   /* the id of the orda_sel to read, or NULL */
    char **names;   /* bound values, as JSON text */
    char **values;
    size_t nbound;
    int64_t limit, offset, count, next, end;
    int page, running;
    char *set;
    yyjson_doc *doc;
    yyjson_arr_iter it;
    orda_row *row;
};

static int new_stmt(orda *db, const char *dataclass, const char *where, const char *columns, const char *order, const char *source, orda_stmt **out) {
    buf name = {0}, attrs = {0}, sorted = {0};
    *out = NULL;
    const char *problem = !put_name(&name, dataclass) ? "invalid dataclass" : !put_columns(&attrs, columns) ? "invalid columns"
                          : !put_order(&sorted, order) ? "invalid order" : NULL;
    int oom = name.oom || attrs.oom || sorted.oom;
    free(name.s);
    orda_stmt *st = problem || oom ? NULL : calloc(1, sizeof *st);
    if (!st) {
        free(attrs.s), free(sorted.s);
        return problem ? misuse(db, problem) : nomem(db);
    }
    *st = (orda_stmt){.db = db, .page = 100, .count = -1, .dataclass = copy(dataclass), .where = copy(where),
                      .columns = copy(columns), .source = copy(source), .attrs = attrs.s, .order = sorted.s};
    if (!st->dataclass || (where && !st->where) || (columns && !st->columns) || (source && !st->source)) {
        orda_finalize(st);
        return nomem(db);
    }
    *out = st;
    return ORDA_OK;
}

int orda_prepare(orda *db, const char *dataclass, const char *where, const char *columns, const char *order, orda_stmt **st) {
    return new_stmt(db, dataclass, where && *where ? where : NULL, columns, order, NULL, st);
}

void orda_reset(orda_stmt *st) {
    char *held = st->set;
    st->set = NULL;
    if (held && !st->source) release_set(st->db, st->dataclass, held);
    free(held);
    yyjson_doc_free(st->doc);
    orda_free_row(st->row);
    st->doc = NULL;
    st->row = NULL;
    st->it = (yyjson_arr_iter){0};
    st->running = 0;
    st->count = -1;
}

void orda_finalize(orda_stmt *st) {
    if (!st) return;
    orda_reset(st);
    while (st->nbound--) free(st->names[st->nbound]), free(st->values[st->nbound]);
    free(st->names), free(st->values), free(st->dataclass), free(st->where), free(st->columns);
    free(st->order), free(st->attrs), free(st->source), free(st);
}

/* Takes over json. */
static int bind_value(orda_stmt *st, const char *name, char *json) {
    char **names, **values;
    size_t i;
    if (!json) return nomem(st->db);
    if (name && *name == ':') name++;
    if (!name || !*name || st->running) {
        free(json);
        return misuse(st->db, st->running ? "reset the statement before binding" : "a placeholder name is needed");
    }
    for (i = 0; i < st->nbound; i++)
        if (!strcmp(st->names[i], name)) {
            set(&st->values[i], json);
            return ORDA_OK;
        }
    if ((names = realloc(st->names, (i + 1) * sizeof *names))) st->names = names;
    if ((values = realloc(st->values, (i + 1) * sizeof *values))) st->values = values;
    char *n = copy(name);
    if (!names || !values || !n) {
        free(json), free(n);
        return nomem(st->db);
    }
    names[i] = n;
    values[i] = json;
    st->nbound++;
    return ORDA_OK;
}

int orda_bind_int64(orda_stmt *st, const char *name, int64_t v) {
    char t[32];
    snprintf(t, sizeof t, "%lld", (long long)v);
    return bind_value(st, name, copy(t));
}
int orda_bind_bool(orda_stmt *st, const char *name, int v) { return bind_value(st, name, copy(v ? "true" : "false")); }
int orda_bind_date(orda_stmt *st, const char *name, int y, int m, int d) {
    char t[64];
    if (y < 1 || y > 9999 || m < 1 || m > 12 || d < 1 || d > 31) return misuse(st->db, "invalid date");
    snprintf(t, sizeof t, "\"%04d-%02d-%02dT00:00:00Z\"", y, m, d);
    return bind_value(st, name, copy(t));
}
static char *mut_text(yyjson_mut_doc *doc, yyjson_mut_val *v) {
    char *t = v ? yyjson_mut_val_write(v, 0, NULL) : NULL;
    yyjson_mut_doc_free(doc);
    return t;
}
int orda_bind_double(orda_stmt *st, const char *name, double v) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (v != v || v - v != 0) {
        yyjson_mut_doc_free(doc);
        return misuse(st->db, "JSON has no NaN or infinity");
    }
    return bind_value(st, name, mut_text(doc, yyjson_mut_real(doc, v)));
}
int orda_bind_text(orda_stmt *st, const char *name, const char *v) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    char *json = mut_text(doc, v ? yyjson_mut_str(doc, v) : yyjson_mut_null(doc));
    return json ? bind_value(st, name, json) : misuse(st->db, "the text is not valid UTF-8");
}
int orda_bind_json(orda_stmt *st, const char *name, const char *json) {
    yyjson_doc *doc = json ? yyjson_read(json, strlen(json), 0) : NULL;
    if (!doc) return misuse(st->db, "invalid JSON");
    yyjson_doc_free(doc);
    return bind_value(st, name, copy(json));
}

/* The bound values as one JSON array (if they are numbered) or object. NULL if there are none, or on a gap. */
static yyjson_doc *bound(const orda_stmt *st) {
    buf b = {0};
    int numbered = st->nbound && st->names[0][0] >= '0' && st->names[0][0] <= '9';
    puts_(&b, numbered ? "[" : "{");
    for (size_t i = 0; i < st->nbound; i++) {
        size_t at = i;
        if (i) puts_(&b, ",");
        if (numbered) {
            char want[24];
            snprintf(want, sizeof want, "%zu", i + 1);
            for (at = 0; at < st->nbound && strcmp(st->names[at], want); at++) {}
            if (at == st->nbound) {
                free(b.s);
                return NULL;
            }
        } else {
            puts_(&b, "\"");
            puts_(&b, st->names[i]);
            puts_(&b, "\":");
        }
        puts_(&b, st->values[at]);
    }
    puts_(&b, numbered ? "]" : "}");
    yyjson_doc *doc = b.oom || !st->nbound ? NULL : yyjson_read(b.s, b.n, 0);
    free(b.s);
    return doc;
}

static int start(orda_stmt *st) {
    orda *db = st->db;
    buf path = {0}, query = {0};
    yyjson_doc *doc = NULL;
    if (st->page < 1 || st->limit < 0 || st->offset < 0) return misuse(db, "page, limit and offset must not be negative");
    put_pct(&path, st->dataclass, strlen(st->dataclass));
    if (st->source) puts_(&path, "/$entityset/"), puts_(&path, st->source);
    else {
        yyjson_doc *values = bound(st);
        const char *problem = st->nbound && !values ? "bind :1, :2 and so on without gaps, or names; not both"
                              : st->nbound && !st->where ? "values were bound but there is no filter"
                              : st->where ? put_filter(&query, st->where, yyjson_doc_get_root(values)) : NULL;
        yyjson_doc_free(values);
        if (problem) {
            free(path.s), free(query.s);
            return misuse(db, problem);
        }
        if (st->order) puts_(&query, st->order);
        puts_(&query, "&$method=entityset&$timeout=600");
    }
    if (st->attrs) puts_(&query, st->attrs);
    int64_t size = st->limit && st->limit < st->page ? st->limit : st->page;
    putf(&query, "&$skip=%lld&$top=%lld", (long long)st->offset, (long long)size);
    int rc = run(db, 0, &path, &query, NULL, &doc);
    if (rc) return rc;
    yyjson_val *body = yyjson_doc_get_root(doc);
    st->running = 1;
    st->doc = doc;
    st->set = st->source ? copy(st->source) : set_id(body);
    st->count = yyjson_get_sint(yyjson_obj_get(body, "__COUNT"));
    st->next = st->offset;
    st->end = st->limit && st->offset + st->limit < st->count ? st->offset + st->limit : st->count;
    return ORDA_OK;
}

/* Take in the page in st->doc. */
static void accept_page(orda_stmt *st) {
    yyjson_val *list = yyjson_obj_get(yyjson_doc_get_root(st->doc), "__ENTITIES");
    size_t n = yyjson_arr_size(list);
    st->it = (yyjson_arr_iter){0};
    if (n) yyjson_arr_iter_init(list, &st->it);
    st->next = n ? st->next + (int64_t)n : st->end;
    if (st->next >= st->end && st->set) {
        if (!st->source) release_set(st->db, st->dataclass, st->set);
        set(&st->set, NULL);
    }
}

int orda_step(orda_stmt *st) {
    orda *db = st->db;
    int rc;
    orda_free_row(st->row);
    st->row = NULL;
    if (!st->running) {
        if ((rc = start(st))) return rc;
        accept_page(st);
    }
    for (;;) {
        yyjson_val *e;
        while ((e = yyjson_arr_iter_next(&st->it)))
            if (yyjson_is_obj(e) && !yyjson_is_null(yyjson_obj_get(e, "__KEY")) && yyjson_obj_get(e, "__KEY")) { /* null: deleted since */
                rc = make_row(db, st->dataclass, e, st->columns, &st->row);
                return rc ? rc : ORDA_ROW;
            }
        yyjson_doc_free(st->doc);
        st->doc = NULL;
        st->it = (yyjson_arr_iter){0};
        if (st->next >= st->end) return ORDA_DONE;
        if (!st->set) return misuse(db, "the server did not return an entity set; use orda_limit and orda_page");
        buf path = {0}, query = {0};
        put_pct(&path, st->dataclass, strlen(st->dataclass));
        puts_(&path, "/$entityset/");
        puts_(&path, st->set);
        if (st->attrs) puts_(&query, st->attrs);
        int64_t left = st->end - st->next;
        putf(&query, "&$skip=%lld&$top=%lld", (long long)st->next, (long long)(left < st->page ? left : st->page));
        if ((rc = run(db, 0, &path, &query, NULL, &st->doc))) return rc;
        accept_page(st);
    }
}

void orda_limit(orda_stmt *st, int64_t limit, int64_t offset) { st->limit = limit, st->offset = offset; }
void orda_page(orda_stmt *st, int n) { st->page = n; }
int64_t orda_count(const orda_stmt *st) { return st->count; }
const orda_row *orda_current(const orda_stmt *st) { return st->row; }

/* ---- single entities */

/* Parse JSON given by the caller. what: for the message. NULL text gives NULL. */
static int parse(orda *db, const char *json, const char *what, yyjson_doc **doc) {
    *doc = json ? yyjson_read(json, strlen(json), YYJSON_READ_BIGNUM_AS_RAW) : NULL;
    if (*doc || !json) return ORDA_OK;
    buf m = {0};
    puts_(&m, what);
    puts_(&m, ": invalid JSON");
    fail(db, ORDA_MISUSE, m.s ? m.s : what);
    free(m.s);
    return ORDA_MISUSE;
}

/* A filter with JSON parameters. where may be NULL. */
static int add_filter(orda *db, buf *query, const char *where, const char *params) {
    yyjson_doc *doc;
    int rc = parse(db, params, "parameters", &doc);
    if (rc) return rc;
    const char *problem = where && *where ? put_filter(query, where, yyjson_doc_get_root(doc)) : doc ? "values were given but there is no filter" : NULL;
    yyjson_doc_free(doc);
    return problem ? misuse(db, problem) : ORDA_OK;
}

int orda_get(orda *db, const char *dataclass, const char *key, const char *columns, orda_row **row) {
    buf path = {0}, query = {0};
    yyjson_doc *doc = NULL;
    *row = NULL;
    int rc = entity_path(db, &path, dataclass, key);
    if (!rc && !put_columns(&query, columns)) rc = misuse(db, "invalid columns");
    if (rc) {
        free(path.s), free(query.s);
        return rc;
    }
    rc = run(db, 0, &path, &query, NULL, &doc);
    if (!rc) rc = make_row(db, dataclass, yyjson_doc_get_root(doc), columns, row);
    yyjson_doc_free(doc);
    return rc;
}

/* Write one JSON object of values, checking names and giving dates their time-zone-free form. */
static int put_values(orda *db, buf *b, const char *dataclass, yyjson_val *values, const orda_row *row) {
    size_t i, max;
    yyjson_val *k, *v;
    if (!yyjson_is_obj(values)) return misuse(db, "values must be a JSON object");
    puts_(b, "{");
    if (row) {
        yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
        char *key = mut_text(doc, yyjson_mut_str(doc, row->key));
        puts_(b, "\"__KEY\":");
        if (key) puts_(b, key);
        else b->oom = 1;
        free(key);
        putf(b, ",\"__STAMP\":%lld", (long long)row->stamp);
    }
    yyjson_obj_foreach(values, i, max, k, v) {
        const char *name = yyjson_get_str(k);
        int y, m, d, meta = !row && (!strcmp(name, "__KEY") || !strcmp(name, "__STAMP"));
        yyjson_val *a = meta || strchr(name, '.') ? NULL : find_attribute(db, dataclass, name);
        if (!a && !meta) {
            buf text = {0};
            puts_(&text, "there is no such attribute: ");
            puts_(&text, name);
            fail(db, ORDA_MISUSE, text.s ? text.s : "");
            free(text.s);
            return ORDA_MISUSE;
        }
        if (i || row) puts_(b, ",");
        put_json(b, k);
        puts_(b, ":");
        if (attribute_is(a, "type", "date") && yyjson_is_str(v) && parse_date(yyjson_get_str(v), &y, &m, &d)) putf(b, "\"%d!%d!%d\"", d, m, y);
        else put_json(b, v);
    }
    puts_(b, "}");
    return ORDA_OK;
}

static int save(orda *db, const char *dataclass, buf *body, int atomic, yyjson_doc **doc) {
    buf path = {0}, query = {0};
    put_name(&path, dataclass);
    puts_(&query, "&$method=update");
    if (atomic) puts_(&query, "&$atomic=true");
    if (body->oom) {
        free(path.s), free(query.s);
        return nomem(db);
    }
    return run(db, 1, &path, &query, body->s, doc);
}

static int save_one(orda *db, const char *dataclass, const orda_row *row, const char *values, orda_row **saved) {
    buf body = {0}, name = {0};
    yyjson_doc *doc = NULL, *reply_doc = NULL;
    if (saved) *saved = NULL;
    int rc = put_name(&name, dataclass) ? load_catalog(db) : misuse(db, "invalid dataclass");
    if (!rc && row && !*row->key) rc = misuse(db, "the row to update must have been read from the server");
    if (!rc) rc = parse(db, values ? values : "", "values", &doc);
    if (!rc) rc = put_values(db, &body, dataclass, yyjson_doc_get_root(doc), row);
    if (!rc) rc = save(db, dataclass, &body, 0, &reply_doc);
    if (!rc && saved) rc = make_row(db, dataclass, yyjson_doc_get_root(reply_doc), NULL, saved);
    yyjson_doc_free(doc), yyjson_doc_free(reply_doc);
    free(body.s), free(name.s);
    return rc;
}

int orda_insert(orda *db, const char *dataclass, const char *values, orda_row **saved) { return save_one(db, dataclass, NULL, values, saved); }
int orda_update(orda *db, const orda_row *row, const char *values, orda_row **saved) { return save_one(db, row->dataclass, row, values, saved); }

int orda_save_many(orda *db, const char *dataclass, const char *changes, int atomic, char **result) {
    buf body = {0}, name = {0};
    yyjson_doc *doc = NULL, *out = NULL;
    yyjson_val *item;
    size_t i, max;
    if (result) *result = NULL;
    int rc = put_name(&name, dataclass) ? load_catalog(db) : misuse(db, "invalid dataclass");
    if (!rc) rc = parse(db, changes ? changes : "", "changes", &doc);
    if (!rc && !yyjson_is_arr(yyjson_doc_get_root(doc))) rc = misuse(db, "changes must be a JSON array");
    puts_(&body, "[");
    yyjson_arr_foreach(yyjson_doc_get_root(doc), i, max, item) {
        if (rc) break;
        if (i) puts_(&body, ",");
        rc = put_values(db, &body, dataclass, item, NULL);
    }
    puts_(&body, "]");
    if (!rc) rc = save(db, dataclass, &body, atomic, &out);
    yyjson_doc_free(doc);
    free(body.s), free(name.s);
    return rc ? rc : give(db, out, result);
}

static int on_entity(orda *db, int post, const orda_row *row, const char *option) {
    buf path = {0}, query = {0};
    int rc = entity_path(db, &path, row->dataclass, row->key);
    puts_(&query, option);
    if (rc) {
        free(path.s), free(query.s);
        return rc;
    }
    return run(db, post, &path, &query, NULL, NULL);
}

int orda_delete(orda *db, const orda_row *row) { return on_entity(db, 1, row, "&$method=delete"); }

static char *lock_name(const orda_row *row) {
    buf b = {0};
    puts_(&b, row->dataclass);
    puts_(&b, " ");
    puts_(&b, row->key);
    return b.s;
}
static size_t find_lock(const orda *db, const char *name) {
    size_t i = 0;
    while (i < db->nlocks && strcmp(db->locks[i], name)) i++;
    return i;
}
int orda_lock(orda *db, const orda_row *row) {
    char **grown = realloc(db->locks, (db->nlocks + 1) * sizeof *grown), *name = lock_name(row);
    if (grown) db->locks = grown;
    int rc = grown && name ? on_entity(db, 0, row, "&$lock=true") : nomem(db);
    if (!rc && find_lock(db, name) == db->nlocks) db->locks[db->nlocks++] = name;
    else free(name);
    return rc;
}
int orda_unlock(orda *db, const orda_row *row) {
    char *name = lock_name(row);
    int rc = name ? on_entity(db, 0, row, "&$lock=false") : nomem(db);
    size_t i = rc ? db->nlocks : find_lock(db, name);
    if (i < db->nlocks) {
        free(db->locks[i]);
        db->locks[i] = db->locks[--db->nlocks];
    }
    free(name);
    return rc;
}

/* ---- many entities */

int orda_delete_where(orda *db, const char *dataclass, const char *where, const char *params) {
    buf path = {0}, query = {0};
    int rc = !put_name(&path, dataclass) ? misuse(db, "invalid dataclass")
             : !where || !where[strspn(where, " \t\r\n")] ? misuse(db, "orda_delete_where needs a filter")
             : add_filter(db, &query, where, params);
    puts_(&query, "&$method=delete");
    if (rc) {
        free(path.s), free(query.s);
        return rc;
    }
    return run(db, 1, &path, &query, NULL, NULL);
}

static int on_attribute(orda *db, const char *dataclass, const char *attribute, const char *option, const char *where, const char *params, int64_t limit, char **result) {
    buf path = {0}, query = {0};
    yyjson_doc *doc = NULL;
    *result = NULL;
    int ok = put_name(&path, dataclass);
    puts_(&path, "/");
    ok = ok && put_attribute(&path, attribute);
    puts_(&query, option);
    int rc = ok ? add_filter(db, &query, where, params) : misuse(db, "invalid dataclass or attribute");
    if (limit > 0) putf(&query, "&$top=%lld", (long long)limit);
    if (rc) {
        free(path.s), free(query.s);
        return rc;
    }
    rc = run(db, 0, &path, &query, NULL, &doc);
    return rc ? rc : give(db, doc, result);
}

int orda_compute(orda *db, const char *dataclass, const char *attribute, const char *function, const char *where, const char *params, char **result) {
    static const char *const known[] = {"sum", "average", "min", "max", "count"};
    char option[32];
    for (size_t i = 0; i < 5; i++)
        if (function && !strcmp(function, known[i])) {
            snprintf(option, sizeof option, "&$compute=%s", known[i]);
            return on_attribute(db, dataclass, attribute, option, where, params, 0, result);
        }
    *result = NULL;
    return misuse(db, "the function must be sum, average, min, max or count");
}

int orda_distinct(orda *db, const char *dataclass, const char *attribute, const char *where, const char *params, int64_t limit, char **result) {
    return on_attribute(db, dataclass, attribute, "&$distinct=true", where, params, limit, result);
}

int orda_explain(orda *db, const char *dataclass, const char *where, const char *params, char **result) {
    buf path = {0}, query = {0}, out = {0};
    yyjson_doc *doc = NULL;
    *result = NULL;
    int rc = put_name(&path, dataclass) ? add_filter(db, &query, where, params) : misuse(db, "invalid dataclass");
    puts_(&query, "&$queryplan=true&$querypath=true&$top=1");
    if (rc) {
        free(path.s), free(query.s);
        return rc;
    }
    if ((rc = run(db, 0, &path, &query, NULL, &doc))) return rc;
    yyjson_val *plan = yyjson_obj_get(yyjson_doc_get_root(doc), "__queryPlan"), *ran = yyjson_obj_get(yyjson_doc_get_root(doc), "__queryPath");
    puts_(&out, "{\"plan\":");
    if (plan) put_json(&out, plan);
    else puts_(&out, "null");
    puts_(&out, ",\"path\":");
    if (ran) put_json(&out, ran);
    else puts_(&out, "null");
    puts_(&out, "}");
    yyjson_doc_free(doc);
    if (out.oom) {
        free(out.s);
        return nomem(db);
    }
    *result = out.s;
    return ORDA_OK;
}

/* ---- selections */

struct orda_sel {
    orda *db;
    char *dataclass, *id;
    int64_t count;
};

/* Takes over path and query. */
static int new_sel(orda *db, const char *dataclass, buf *path, buf *query, orda_sel **out) {
    yyjson_doc *doc = NULL;
    puts_(query, "&$method=entityset&$timeout=600&$skip=0&$top=1");
    int rc = run(db, 0, path, query, NULL, &doc);
    if (rc) return rc;
    yyjson_val *body = yyjson_doc_get_root(doc);
    orda_sel *s = calloc(1, sizeof *s);
    if (s) {
        *s = (orda_sel){db, copy(dataclass), set_id(body), yyjson_get_sint(yyjson_obj_get(body, "__COUNT"))};
        if (!s->dataclass || !s->id) {
            free(s->dataclass), free(s->id), free(s);
            s = NULL;
        }
    }
    yyjson_doc_free(doc);
    *out = s;
    return s ? ORDA_OK : fail(db, ORDA_NETWORK, "the server did not return an entity set");
}

int orda_select(orda *db, const char *dataclass, const char *where, const char *params, const char *order, orda_sel **sel) {
    buf path = {0}, query = {0};
    *sel = NULL;
    int rc = put_name(&path, dataclass) ? add_filter(db, &query, where, params) : misuse(db, "invalid dataclass");
    if (!rc && !put_order(&query, order)) rc = misuse(db, "invalid order");
    if (rc) {
        free(path.s), free(query.s);
        return rc;
    }
    return new_sel(db, dataclass, &path, &query, sel);
}

static void put_sel(buf *path, const orda_sel *s) {
    put_pct(path, s->dataclass, strlen(s->dataclass));
    puts_(path, "/$entityset/");
    puts_(path, s->id);
}
static int derive(const orda_sel *s, buf *query, int rc, orda_sel **out) {
    buf path = {0};
    *out = NULL;
    if (rc) {
        free(query->s);
        return rc;
    }
    put_sel(&path, s);
    return new_sel(s->db, s->dataclass, &path, query, out);
}

int orda_sel_filter(const orda_sel *s, const char *where, const char *params, orda_sel **out) {
    buf query = {0};
    int rc = where && *where ? add_filter(s->db, &query, where, params) : misuse(s->db, "a filter is needed");
    return derive(s, &query, rc, out);
}
int orda_sel_order(const orda_sel *s, const char *order, orda_sel **out) {
    buf query = {0};
    int rc = put_order(&query, order) ? ORDA_OK : misuse(s->db, "invalid order");
    return derive(s, &query, rc, out);
}
int orda_sel_clean(const orda_sel *s, orda_sel **out) {
    buf query = {0};
    puts_(&query, "&$clean=true");
    return derive(s, &query, ORDA_OK, out);
}

static int with(const orda_sel *a, const char *op, const orda_sel *b, buf *query) {
    if (a->db != b->db || strcmp(a->dataclass, b->dataclass)) return misuse(a->db, "both selections must come from the same connection and dataclass");
    puts_(query, "&$logicOperator=");
    puts_(query, op);
    puts_(query, "&$otherCollection=");
    puts_(query, b->id);
    return ORDA_OK;
}
int orda_sel_combine(const orda_sel *a, orda_set_operator op, const orda_sel *b, orda_sel **out) {
    buf query = {0};
    int rc = with(a, op == ORDA_UNION ? "OR" : op == ORDA_DIFFERENCE ? "EXCEPT" : "AND", b, &query);
    return derive(a, &query, rc, out);
}
int orda_sel_intersects(const orda_sel *a, const orda_sel *b, int *yes) {
    buf path = {0}, query = {0};
    yyjson_doc *doc = NULL;
    *yes = 0;
    int rc = with(a, "INTERSECT", b, &query);
    if (rc) return rc;
    put_sel(&path, a);
    if ((rc = run(a->db, 0, &path, &query, NULL, &doc))) return rc;
    yyjson_val *v = yyjson_doc_get_root(doc);
    *yes = yyjson_get_bool(yyjson_is_obj(v) ? yyjson_obj_get(v, "result") : v);
    yyjson_doc_free(doc);
    return ORDA_OK;
}
int64_t orda_sel_count(const orda_sel *s) { return s->count; }
const char *orda_sel_id(const orda_sel *s) { return s->id; }
int orda_sel_rows(const orda_sel *s, const char *columns, orda_stmt **st) { return new_stmt(s->db, s->dataclass, NULL, columns, NULL, s->id, st); }
void orda_sel_release(orda_sel *s) {
    if (!s) return;
    release_set(s->db, s->dataclass, s->id);
    free(s->dataclass), free(s->id), free(s);
}

/* ---- files */

int orda_upload(orda *db, FILE *f, int is_image, char **value) {
    yyjson_doc *doc = NULL;
    *value = NULL;
    long begin = ftell(f), end;
    if (begin < 0 || fseek(f, 0, SEEK_END) || (end = ftell(f)) < begin || fseek(f, begin, SEEK_SET)) return misuse(db, "the file to upload must be seekable");
    int rc = perform(db, &(request){.post = 1, .path = "$upload", .query = is_image ? "&$rawPict=true" : "&$binary=true", .file = f, .size = end - begin}, &doc);
    if (rc) return rc;
    yyjson_val *id = yyjson_obj_get(yyjson_doc_get_root(doc), "ID");
    buf b = {0};
    puts_(&b, "{\"ID\":");
    if (id) put_json(&b, id);
    puts_(&b, "}");
    yyjson_doc_free(doc);
    if (!id || b.oom) {
        free(b.s);
        return fail(db, ORDA_NETWORK, "the server did not return an upload id");
    }
    *value = b.s;
    return ORDA_OK;
}

int orda_download(orda *db, const char *uri, FILE *f) {
    const char *s = uri ? strstr(uri, "/rest/") : NULL;
    if (!s) return misuse(db, "unexpected URI");
    s += 6;
    size_t n = strcspn(s, "?");
    char *path = copyn(s, n);
    buf query = {0};
    if (s[n]) puts_(&query, "&"), puts_(&query, s + n + 1);
    int rc = path && !query.oom ? perform(db, &(request){.path = path, .query = query.s, .sink = f}, NULL) : nomem(db);
    free(path), free(query.s);
    return rc;
}

/* ---- functions. Each takes over path */

static int invoke(orda *db, buf *path, int ok, const char *args, char **result) {
    yyjson_doc *doc = NULL, *out = NULL;
    if (result) *result = NULL;
    int rc = ok ? parse(db, args, "arguments", &doc) : misuse(db, "invalid function name");
    if (!rc && doc && !yyjson_is_arr(yyjson_doc_get_root(doc))) rc = misuse(db, "arguments must be a JSON array");
    yyjson_doc_free(doc);
    if (rc) {
        free(path->s);
        return rc;
    }
    rc = run(db, 1, path, NULL, args ? args : "[]", &out);
    return rc ? rc : give(db, out, result);
}

int orda_call(orda *db, const char *function, const char *args, char **result) {
    buf path = {0};
    const char *dot = function ? strchr(function, '.') : NULL;
    int ok = 1;
    if (dot) {
        char *class = copyn(function, (size_t)(dot - function));
        ok = class && put_name(&path, class);
        free(class);
        puts_(&path, "/");
    } else puts_(&path, "$catalog/");
    ok = ok && put_name(&path, dot ? dot + 1 : function);
    return invoke(db, &path, ok, args, result);
}
int orda_call_row(orda *db, const orda_row *row, const char *function, const char *args, char **result) {
    buf path = {0};
    if (result) *result = NULL;
    int rc = entity_path(db, &path, row->dataclass, row->key);
    if (rc) {
        free(path.s);
        return rc;
    }
    puts_(&path, "/");
    return invoke(db, &path, put_name(&path, function), args, result);
}
int orda_call_sel(const orda_sel *s, const char *function, const char *args, char **result) {
    buf path = {0};
    put_name(&path, s->dataclass);
    puts_(&path, "/");
    int ok = put_name(&path, function);
    puts_(&path, "/$entityset/");
    puts_(&path, s->id);
    return invoke(s->db, &path, ok, args, result);
}
int orda_call_singleton(orda *db, const char *singleton, const char *function, const char *args, char **result) {
    buf path = {0};
    puts_(&path, "$singleton/");
    int ok = put_name(&path, singleton);
    puts_(&path, "/");
    ok = ok && put_name(&path, function);
    return invoke(db, &path, ok, args, result);
}
