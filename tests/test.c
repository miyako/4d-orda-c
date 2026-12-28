/* Runs from the top folder. Needs python3, for the mock server. */
#define _GNU_SOURCE
#include "../include/orda.h"
#include "../src/wire.h"
#include <glob.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int checks, failed;
static const char *flag = "";
static void result(int ok, int line, const char *what, const char *want, const char *got) {
    checks++;
    if (ok) return;
    failed++;
    printf("FAIL %s line %d: %s\n  want %s\n  got  %s\n", flag, line, what, want ? want : "NULL", got ? got : "NULL");
}
static void same_text(int line, const char *what, const char *want, const char *got) {
    result(want == got || (want && got && !strcmp(want, got)), line, what, want, got);
}
static void same_int(int line, const char *what, int64_t want, int64_t got) {
    char w[32], g[32];
    snprintf(w, sizeof w, "%lld", (long long)want);
    snprintf(g, sizeof g, "%lld", (long long)got);
    result(want == got, line, what, w, g);
}
#define TEXT(want, got) same_text(__LINE__, #got, want, got)
#define INT(want, got) same_int(__LINE__, #got, want, got)
/* For a call that gives JSON through its last argument, out. */
#define JSON(want, call) do { char *out = NULL; INT(ORDA_OK, call); TEXT(want, out); orda_free(out); } while (0)

static char *slurp(const char *path, size_t *n) {
    FILE *f = fopen(path, "rb");
    if (!f) exit((perror(path), 2));
    char *s = malloc(1 << 20);
    *n = fread(s, 1, (1 << 20) - 1, f);
    s[*n] = 0;
    fclose(f);
    return s;
}

static void vectors(void) {
    size_t n, i, max;
    char *text = slurp("tests/spec/vectors.json", &n);
    yyjson_doc *doc = yyjson_read(text, n, 0);
    yyjson_val *root = yyjson_doc_get_root(doc), *c;
#define EACH(name) yyjson_arr_foreach(yyjson_obj_get(root, name), i, max, c)
#define S(name) yyjson_get_str(yyjson_obj_get(c, name))
    EACH("bind") {
        buf b = {0};
        yyjson_val *p = yyjson_obj_get(c, "params");
        TEXT(NULL, put_filter(&b, S("filter"), yyjson_is_null(p) ? NULL : p));
        TEXT(S("query"), b.s ? b.s + 1 : NULL);
        free(b.s);
    }
    EACH("bind_errors") {
        buf b = {0};
        yyjson_val *p = yyjson_obj_get(c, "params");
        INT(1, put_filter(&b, S("filter"), yyjson_is_null(p) ? NULL : p) != NULL);
        free(b.s);
    }
    EACH("entity_path") {
        buf b = {0};
        yyjson_val *k = yyjson_obj_get(c, "key");
        char *key = yyjson_is_str(k) ? copy(yyjson_get_str(k)) : yyjson_val_write(k, 0, NULL);
        put_entity(&b, S("dataclass"), key, !strcmp(S("style"), "bracket"));
        TEXT(S("path"), b.s);
        free(key), free(b.s);
    }
    EACH("decode_date") {
        int y, m, d;
        char got[16];
        if (!S("in")) continue;
        int ok = parse_date(S("in"), &y, &m, &d);
        if (ok) snprintf(got, sizeof got, "%04d-%02d-%02d", y % 10000, m % 100, d % 100);
        TEXT(S("out"), ok ? got : NULL);
    }
    EACH("errors") {
        static const struct { const char *name; int rc; } kinds[] = {{"ServerError", ORDA_SERVER}, {"StaleEntityError", ORDA_STALE},
            {"LockedError", ORDA_LOCKED}, {"AuthError", ORDA_AUTH}, {"NoLicenseError", ORDA_NO_LICENSE}};
        buf m = {0};
        int64_t code;
        int want = 0;
        for (int k = 0; k < 5; k++) if (S("raises") && !strcmp(S("raises"), kinds[k].name)) want = kinds[k].rc;
        INT(want, check_response(yyjson_get_int(yyjson_obj_get(c, "status")), yyjson_obj_get(c, "body"), &m, &code));
        free(m.s);
    }
    static const char *const bad[] = {"", "a b", "a.", "1a", "a/b", "a,,b", "a,"};
    for (i = 0; i < 7; i++) {
        buf b = {0};
        INT(0, put_name(&b, bad[i]));
        if (i) INT(0, put_columns(&b, bad[i]));
        free(b.s);
    }
    buf b = {0};
    INT(1, put_order(&b, "a desc, b.c  ASC,d"));
    INT(0, put_order(&b, "a desc x"));
    INT(1, put_columns(&b, " a , b.* , *"));
    free(b.s);
    yyjson_doc_free(doc);
    free(text);
}

/* ---- the mock server */

static char url[64];
static pid_t server;
/* Starts a script and gives the first line it prints. Its stderr goes to the file log, if any. */
static void start(const char *script, const char *option, const char *log, char line[128]) {
    int p[2];
    if (pipe(p)) exit(2);
    if (!(server = fork())) {
        dup2(p[1], 1);
        if (log && !freopen(log, "w", stderr)) _exit(126);
        execlp("python3", "python3", script, "0", *option ? option : NULL, NULL);
        _exit(127);
    }
    close(p[1]);
    FILE *f = fdopen(p[0], "r");
    if (!fgets(line, 128, f)) exit((printf("cannot start %s\n", script), 2));
    fclose(f);
}
static void start_server(const char *option) {
    char line[128];
    start("tests/spec/mock4d.py", option, NULL, line);
    if (!strstr(line, "http")) exit((puts("cannot start the mock server"), 2));
    snprintf(url, sizeof url, "%.*s", (int)strcspn(strstr(line, "http"), "\n"), strstr(line, "http"));
}
static int control(const char *what, const char *field) {
    char command[256], reply[512];
    snprintf(command, sizeof command, "curl -s %s/mock/%s", url, what);
    FILE *f = popen(command, "r");
    size_t n = fread(reply, 1, sizeof reply, f);
    pclose(f);
    yyjson_doc *doc = yyjson_read(reply, n, 0);
    int v = yyjson_get_int(yyjson_obj_get(yyjson_doc_get_root(doc), field));
    yyjson_doc_free(doc);
    return v;
}

static const char henry[] = "{\"name\":\"Henry\",\"password\":\"123\"}";

/* The IDs that a statement gives, as text; finalizes it. */
static const char *ids(orda_stmt *st) {
    static char out[512];
    int n = 0, rc;
    out[0] = 0;
    while ((rc = orda_step(st)) == ORDA_ROW) n += snprintf(out + n, sizeof out - (size_t)n, "%s%lld", n ? " " : "", (long long)orda_int64(orda_current(st), "ID"));
    if (rc != ORDA_DONE) snprintf(out, sizeof out, "error %d", rc);
    orda_finalize(st);
    return out;
}
static const char *query(orda *db, const char *where, const char *name, const char *json, int limit, int offset, int page) {
    orda_stmt *st;
    if (orda_prepare(db, "Employee", where, "ID", "ID", &st)) return orda_errmsg(db);
    if (name) orda_bind_json(st, name, json);
    orda_limit(st, limit, offset);
    orda_page(st, page);
    return ids(st);
}
static const char *read_sel(const orda_sel *s) {
    orda_stmt *st;
    if (orda_sel_rows(s, "ID", &st)) return "error";
    orda_page(st, 4);
    return ids(st);
}

static void reading(orda *db) {
    orda_stmt *st;
    INT(ORDA_OK, orda_prepare(db, "Employee", "salary > :min", "ID, lastName, employer.name, hired", "salary desc", &st));
    INT(-1, orda_count(st));
    INT(ORDA_OK, orda_bind_int64(st, "min", 23000));
    for (int again = 0; again < 2; again++) {
        INT(ORDA_ROW, orda_step(st));
        const orda_row *r = orda_current(st);
        INT(2, orda_count(st));
        INT(4, orda_columns(r));
        TEXT("lastName", orda_column_name(r, 1));
        INT(25, orda_int64(r, "ID"));
        TEXT("Smith", orda_text(r, "lastName"));
        TEXT("Globex", orda_text(r, "employer.name"));
        TEXT("2020-02-25", orda_text(r, "hired"));
        INT(ORDA_DATE, orda_column_type(r, "hired"));
        INT(ORDA_MISUSE, orda_bind_int64(st, "min", 1));
        orda_reset(st);
    }
    orda_finalize(st);
    TEXT("4 5 6 7 8 9 10 11 12 13", query(db, NULL, NULL, NULL, 10, 3, 4));
    TEXT("1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20 21 22 23 24 25", query(db, NULL, NULL, NULL, 0, 0, 7));
    INT(ORDA_OK, orda_prepare(db, "Employee", NULL, NULL, NULL, &st));
    orda_page(st, 3);
    INT(ORDA_ROW, orda_step(st));
    INT(1, control("state", "sets"));
    orda_finalize(st);
    INT(0, control("state", "sets"));

    static const char *const names[] = {"O'Reilly", "Quote\"d", "\xc3\x89lan", "Back\\"};
    for (int i = 0; i < 4; i++) {
        INT(ORDA_OK, orda_prepare(db, "Employee", "lastName = :1", "lastName", NULL, &st));
        INT(ORDA_OK, orda_bind_text(st, "1", names[i]));
        INT(ORDA_ROW, orda_step(st));
        TEXT(names[i], orda_text(orda_current(st), "lastName"));
        orda_finalize(st);
    }
    INT(ORDA_OK, orda_prepare(db, "Employee", "hired = :d AND salary > :s", "ID", NULL, &st));
    INT(ORDA_OK, orda_bind_date(st, ":d", 2020, 2, 7));
    INT(ORDA_OK, orda_bind_double(st, "s", 0.5));
    INT(ORDA_MISUSE, orda_bind_double(st, "s", 1e308 * 10));
    TEXT("7", ids(st));
    TEXT("", query(db, "email === :1", "1", "\"@\"", 0, 0, 100));
    TEXT("1 2", query(db, "email = :1", "1", "\"@\"", 2, 0, 100));
    TEXT("3", query(db, "badge = :1", "1", "9007199254740995", 0, 0, 100));
    TEXT("error 1", query(db, "salary > 1", "1", "5", 0, 0, 100));
    TEXT("error 1", query(db, NULL, "1", "5", 0, 0, 100));
    TEXT("error 4", query(db, "nope = 1", NULL, NULL, 0, 0, 100));
    INT(500, orda_http_status(db));
    INT(1500, orda_server_code(db));
    INT(1, strstr(orda_last_error_json(db), "__ERROR") != NULL);
    INT(ORDA_MISUSE, orda_prepare(db, "Emp/loyee", NULL, NULL, NULL, &st));
    orda_finalize(st);

    orda_row *r;
    INT(ORDA_OK, orda_get(db, "Employee", "1", NULL, &r));
    INT(ORDA_REF, orda_column_type(r, "employer"));
    TEXT("2", orda_text(r, "employer"));
    INT(ORDA_NULL, orda_column_type(r, "photo"));
    TEXT(NULL, orda_text(r, "photo"));
    INT(ORDA_DOUBLE, orda_column_type(r, "salary"));
    INT(1, orda_double(r, "salary") == 1000);
    INT(ORDA_NULL, orda_column_type(r, "nothing"));
    orda_free_row(r);
    INT(ORDA_OK, orda_get(db, "Employee", "1", "ID, employer.*", &r));
    INT(ORDA_JSON, orda_column_type(r, "employer"));
    INT(1, strstr(orda_text(r, "employer"), "\"name\":\"Globex\"") != NULL);
    orda_free_row(r);
    INT(ORDA_OK, orda_get(db, "Company", "1", "staff.hired", &r));
    INT(0, strncmp(orda_text(r, "staff.hired"), "[\"2020-02-02\",\"2020-02-04\"", 26));
    orda_free_row(r);
    INT(ORDA_OK, orda_get(db, "Company", "1", NULL, &r));
    INT(ORDA_DEFERRED, orda_column_type(r, "staff"));
    orda_free_row(r);
    INT(ORDA_SERVER, orda_get(db, "Company", "99", NULL, &r));
    orda_free_row(r);

    JSON("6000", orda_compute(db, "Employee", "salary", "sum", "salary <= :1", "[3000]", &out));
    JSON("[\"Acme\",\"Globex\"]", orda_distinct(db, "Company", "name", NULL, NULL, 0, &out));
    char *plan;
    INT(ORDA_OK, orda_explain(db, "Employee", "salary > :1", "[1000]", &plan));
    INT(1, plan && strstr(plan, "\"recordsfounds\":24") != NULL);
    orda_free(plan);
    INT(ORDA_MISUSE, orda_compute(db, "Employee", "salary", "median", NULL, NULL, &plan));
}

static void writing(orda *db) {
    orda_row *row, *newer, *one;
    INT(ORDA_OK, orda_insert(db, "Employee", "{\"lastName\":\"New\",\"hired\":\"2026-12-26\",\"employer\":{\"__KEY\":\"1\"}}", &row));
    TEXT("2026-12-26", orda_text(row, "hired"));
    TEXT("1", orda_text(row, "employer"));
    INT(ORDA_OK, orda_update(db, row, "{\"lastName\":\"Newer\"}", &newer));
    INT(ORDA_STALE, orda_update(db, row, "{\"lastName\":\"Lost\"}", NULL));
    INT(ORDA_OK, orda_delete(db, newer));
    orda_free_row(row), orda_free_row(newer);
    INT(ORDA_MISUSE, orda_insert(db, "Employee", "{\"nope\":1}", &row));
    TEXT("there is no such attribute: nope", orda_errmsg(db));
    INT(ORDA_MISUSE, orda_insert(db, "Employee", "{oops", &row));

    INT(ORDA_SERVER, orda_save_many(db, "Employee", "[{\"__KEY\":\"1\",\"__STAMP\":1,\"salary\":9},{\"__KEY\":\"99\",\"__STAMP\":1,\"salary\":9}]", 1, NULL));
    INT(ORDA_OK, orda_get(db, "Employee", "1", NULL, &one));
    INT(1000, orda_int64(one, "salary"));
    orda_free_row(one);
    INT(ORDA_OK, orda_save_many(db, "Employee", "[{\"__KEY\":\"1\",\"__STAMP\":1,\"salary\":1000},{\"lastName\":\"Extra\",\"hired\":\"2020-01-02\"}]", 1, NULL));
    INT(ORDA_OK, orda_get(db, "Employee", "1", NULL, &row));
    INT(ORDA_OK, orda_update(db, row, "{\"badge\":9223372036854775807}", &one));
    INT(INT64_MAX, orda_int64(one, "badge"));
    TEXT("9223372036854775807", orda_text(one, "badge"));
    orda_free_row(row);
    INT(ORDA_OK, orda_delete_where(db, "Employee", "salary > :x", "{\"x\":20000}"));
    JSON("21", orda_compute(db, "Employee", "ID", "count", NULL, NULL, &out));
    INT(ORDA_MISUSE, orda_delete_where(db, "Employee", "  ", NULL));

    JSON("21", orda_call(db, "Employee.headcount", NULL, &out));
    JSON("\"Employee 1\"", orda_call_row(db, one, "describe", "[]", &out));
    JSON("[1,\"a\"]", orda_call(db, "echo", "[1, \"a\"]", &out));
    INT(ORDA_MISUSE, orda_call(db, "echo", "{}", NULL));

    static char data[300000], got[300001];
    for (size_t i = 0; i < sizeof data; i++) data[i] = (char)((i * 2654435761u) >> 13);
    FILE *in = tmpfile(), *out_file = tmpfile();
    fwrite("skip", 1, 4, in);
    fwrite(data, 1, sizeof data, in);
    fseek(in, 4, SEEK_SET);
    control("expire", "seats"); /* the first upload is refused, and must be sent again whole */
    char *value;
    INT(ORDA_OK, orda_upload(db, in, 1, &value));
    char values[256];
    snprintf(values, sizeof values, "{\"photo\":%s}", value ? value : "null");
    INT(ORDA_OK, orda_update(db, one, values, &row));
    INT(ORDA_DEFERRED, orda_column_type(row, "photo"));
    INT(ORDA_OK, orda_download(db, orda_text(row, "photo"), out_file));
    INT(ORDA_SERVER, orda_download(db, "/rest/Employee(999)/photo", out_file));
    rewind(out_file);
    INT(sizeof data, (int64_t)fread(got, 1, sizeof got, out_file));
    INT(0, memcmp(data, got, sizeof data));
    orda_free(value);
    orda_free_row(one), orda_free_row(row);
    fclose(in), fclose(out_file);
}

static void selections(orda *db) {
    orda_sel *rich, *acme, *s, *t, *company;
    orda_stmt *st;
    int yes;
    INT(ORDA_OK, orda_select(db, "Employee", "salary > :1", "[15000]", "ID", &rich));
    INT(ORDA_OK, orda_select(db, "Employee", "employer.name === :co", "{\"co\":\"Acme\"}", NULL, &acme));
    INT(10, orda_sel_count(rich));
    TEXT("16 17 18 19 20 21 22 23 24 25", read_sel(rich));
    TEXT("16 17 18 19 20 21 22 23 24 25", read_sel(rich));
#define THEN(want, call) do { INT(ORDA_OK, call); TEXT(want, read_sel(s)); orda_sel_release(s); } while (0)
    THEN("16 18 20 22 24", orda_sel_combine(rich, ORDA_INTERSECTION, acme, &s));
    THEN("17 19 21 23 25", orda_sel_combine(rich, ORDA_DIFFERENCE, acme, &s));
    THEN("16 17", orda_sel_filter(rich, "ID <= :max", "{\"max\":17}", &s));
    INT(ORDA_OK, orda_sel_combine(rich, ORDA_UNION, acme, &s));
    INT(17, orda_sel_count(s));
    orda_sel_release(s);
    INT(ORDA_OK, orda_sel_order(rich, "ID desc", &s));
    INT(ORDA_OK, orda_sel_rows(s, NULL, &st));
    orda_limit(st, 3, 2);
    orda_page(st, 2);
    TEXT("23 22 21", ids(st));
    orda_sel_release(s);
    INT(ORDA_OK, orda_sel_intersects(rich, acme, &yes));
    INT(1, yes);
    INT(ORDA_OK, orda_select(db, "Employee", "salary < 3000", NULL, NULL, &s));
    INT(ORDA_OK, orda_sel_intersects(rich, s, &yes));
    INT(0, yes);
    orda_sel_release(s);
    JSON("10", orda_call_sel(rich, "headcount", NULL, &out));
    orda_row *row;
    INT(ORDA_OK, orda_get(db, "Employee", "20", NULL, &row));
    INT(ORDA_OK, orda_delete(db, row));
    orda_free_row(row);
    TEXT("16 17 18 19 21 22 23 24 25", read_sel(rich));
    INT(ORDA_OK, orda_sel_clean(rich, &t));
    INT(9, orda_sel_count(t));
    orda_sel_release(t);
    INT(ORDA_OK, orda_select(db, "Company", NULL, NULL, NULL, &company));
    INT(ORDA_MISUSE, orda_sel_combine(acme, ORDA_UNION, company, &s));
    orda_sel_release(s), orda_sel_release(company);
    INT(2, control("state", "sets"));
    orda_sel_release(rich), orda_sel_release(acme);
    INT(0, control("state", "sets"));
}

static char session[64];
static int saved(void) {
    glob_t g;
    char pattern[128];
    snprintf(pattern, sizeof pattern, "%s.????????????????????????????????", session);
    int n = glob(pattern, 0, NULL, &g) ? 0 : (int)g.gl_pathc;
    globfree(&g);
    return n;
}
static int get_one(const char *credentials) {
    orda *db;
    orda_row *row = NULL;
    int rc = orda_open(&(orda_options){.url = url, .credentials = credentials, .session = session}, &db);
    if (!rc) rc = orda_get(db, "Employee", "1", NULL, &row);
    orda_free_row(row);
    orda_close(db);
    return rc;
}

static void sessions(orda *db) {
    orda *other;
    orda_row *row;
    char *text;
    INT(ORDA_OK, orda_open(&(orda_options){.url = url, .credentials = henry, .session = session}, &other));
    INT(ORDA_OK, orda_catalog(other, &text));
    orda_free(text);
    INT(0, saved()); /* a guest read is not a login */
    orda_close(other);
    for (int i = 0; i < 5; i++) INT(ORDA_OK, get_one(henry));
    INT(1, saved());
    INT(2, control("state", "seats"));
    INT(ORDA_OK, get_one("{\"password\":\"123\", \"name\":\"Henry\"}")); /* order does not matter */
    INT(ORDA_AUTH, get_one("{\"name\":\"Henry\",\"password\":\"wrong\"}"));
    INT(1, saved());
    INT(ORDA_NO_LICENSE, get_one("{\"name\":\"Alice\",\"password\":\"123\"}"));

    INT(ORDA_OK, orda_get(db, "Employee", "1", NULL, &row));
    INT(ORDA_OK, orda_lock(db, row));
    INT(ORDA_OK, orda_open(&(orda_options){.url = url, .credentials = henry, .session = session}, &other));
    INT(ORDA_LOCKED, orda_update(other, row, "{\"salary\":5}", NULL));
    control("expire", "seats");
    INT(ORDA_AUTH, orda_delete(db, row)); /* lost locks are reported */
    orda_free_row(row);

    control("reset", "seats");
    fflush(stdout);
    for (int i = 0; i < 12; i++)
        if (!fork()) _exit(get_one(henry));
    int bad = 0, status;
    for (int i = 0; i < 12; i++) {
        waitpid(-1, &status, 0);
        bad += status != 0;
    }
    INT(0, bad);
    INT(1, control("state", "seats")); /* one login for twelve processes */
    INT(ORDA_OK, orda_get(other, "Employee", "1", NULL, &row));
    orda_free_row(row);
    INT(ORDA_OK, orda_logout(other));
    INT(0, saved());
    orda_close(other);
    INT(ORDA_OK, orda_open(&(orda_options){.url = url, .credentials = "{\"name\":\"x\",\"password\":\"no\"}"}, &other));
    TEXT("\"Wrong password\"", orda_login_result(other));
    orda_close(other);
}

/* The server drops a kept-alive connection without answering: a write must be sent once, and reported. */
static void lost_writes(void) {
    char log[] = "/tmp/orda-c-XXXXXX", line[128], at[64];
    int fd = mkstemp(log);
    if (fd < 0) exit(2);
    close(fd);
    start("tests/spec/drop.py", "", log, line);
    snprintf(at, sizeof at, "http://127.0.0.1:%d", atoi(line));
    for (int i = 0; i < 3; i++) {
        orda *db;
        char *text;
        INT(ORDA_OK, orda_open(&(orda_options){.url = at}, &db));
        INT(ORDA_OK, orda_catalog(db, &text)); /* leaves a connection open */
        orda_free(text);
        if (i == 0) INT(ORDA_NETWORK, orda_call(db, "write", "[1]", NULL));
        if (i == 1) INT(ORDA_NETWORK, orda_logout(db)); /* no body */
        if (i == 2) {
            FILE *f = tmpfile();
            if (!f) exit(2);
            fputs("data", f), rewind(f);
            INT(ORDA_NETWORK, orda_upload(db, f, 0, &text));
            fclose(f);
        }
        orda_close(db);
        size_t n;
        int posts = 0;
        char *all = slurp(log, &n);
        for (char *s = all; (s = strstr(s, "POST ")); s++) posts++;
        free(all);
        INT(i + 1, posts);
    }
    kill(server, SIGKILL);
    waitpid(server, NULL, 0);
    unlink(log);
}

int main(void) {
    orda *db;
    vectors();
    lost_writes();
    static void (*const parts[])(orda *) = {reading, writing, selections, sessions};
    for (int legacy = 0; legacy < 2; legacy++) {
        flag = legacy ? "--legacy" : "";
        start_server(flag);
        char dir[] = "/tmp/orda-c-XXXXXX";
        if (!mkdtemp(dir)) return 2;
        snprintf(session, sizeof session, "%s/s", dir);
        for (int i = 0; i < 4; i++) {
            control("reset", "seats");
            INT(ORDA_OK, orda_open(&(orda_options){.url = url, .credentials = henry}, &db));
            parts[i](db);
            orda_close(db);
        }
        char command[96];
        snprintf(command, sizeof command, "rm -r %s", dir);
        if (system(command)) puts(command);
        kill(server, SIGKILL);
        waitpid(server, NULL, 0);
    }
    INT(ORDA_NETWORK, orda_open(&(orda_options){.url = "http://127.0.0.1:1", .credentials = henry}, &db));
    orda_close(db);
    INT(ORDA_MISUSE, orda_open(&(orda_options){.url = "http://user:pass@host"}, &db));
    orda_close(db);
    INT(ORDA_MISUSE, orda_open(&(orda_options){.url = "http://host", .credentials = henry, .session = "/nowhere/s"}, &db));
    orda_close(db);
    printf("%d/%d checks passed\n", checks - failed, checks);
    return failed != 0;
}
