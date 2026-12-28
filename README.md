# ORDA for C

Query and update a 4D datastore from C or C++, over REST. SQLite-style API, 4D query syntax, no SQL.
**Unofficial; not affiliated with 4D.** Prototype: not yet verified against a real 4D server.

C11, libcurl and OpenSSL's libcrypto. A copy of [yyjson](https://github.com/ibireme/yyjson) 0.12.0 (MIT licence) is
included, because it keeps 64-bit integers exact. Written for Linux and macOS, tested on Linux. On Windows, saved
sessions are not available and the build has not been tried.

```c
orda *db;
orda_stmt *st;
int rc = orda_open(&(orda_options){ .url = "https://host", .session = "4d-session",
                   .credentials = "{\"name\":\"Henry\",\"password\":\"...\"}" }, &db);
if (!rc) rc = orda_prepare(db, "Employee", "salary > :min", "ID, lastName, employer.name", "lastName", &st);
if (!rc) {
    orda_bind_int64(st, "min", 20000);
    while ((rc = orda_step(st)) == ORDA_ROW)
        puts(orda_text(orda_current(st), "lastName"));
    orda_finalize(st);
}
if (rc != ORDA_DONE) fprintf(stderr, "%s\n", orda_errmsg(db));
orda_close(db);
```

`include/orda.h` documents every function: rows, writes, selections, files and 4D functions.

    cmake -S . -B build && cmake --build build && cmake --install build

- One thread at a time per handle.
- A write is never repeated after a network failure. `ORDA_NETWORK` means it may or may not have been applied.
- `timeout_ms` covers a whole request, 30 seconds by default. Raise it for large files.
- In 4D: enable *Expose as REST server*, use force login, and write an exposed `authentify()` that calls
  `Session.setPrivileges()`. Without force login, every exposed table is open to anyone.
- `=` treats `@` as a wildcard, even in bound values. Use `===` for exact matches.
- 4D has no standard "wrong password" reply. Check the login result, or expect an authentication error from the first
  read.
- In services, pass a saved session, so that workers share one 4D session and licence. Each server and login gets its
  own file beside the path you give. Keep that folder private: the files are logins. With a saved session, login
  happens at the first request that needs it, not when connecting.
- The protocol rules, limits and open questions are in [`4d-orda-spec`](https://github.com/miyako/4d-orda-spec).

## Tests

    cmake -S . -B build -DORDA_SANITIZE=ON && cmake --build build && ctest --test-dir build --output-on-failure

They need python3 for the mock server, and the curl command. `tests/spec/` is a copy of `conformance/` from
[`4d-orda-spec`](https://github.com/miyako/4d-orda-spec).
