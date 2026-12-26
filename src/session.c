#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE
#define _DARWIN_C_SOURCE
#include "session.h"
#include "wire.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
int session_open(session_file *f, const char *path, const char *identity) {
    (void)f, (void)path, (void)identity;
    errno = ENOSYS;
    return 0;
}
char *session_load(const session_file *f) { return (void)f, NULL; }
void session_save(const session_file *f, const char *cookies) { (void)f, (void)cookies; }
void session_clear(const session_file *f) { (void)f; }
int session_lock(const session_file *f) { return (void)f, -1; }
void session_unlock(int lock) { (void)lock; }
void session_free(session_file *f) { (void)f; }
#else

#include <fcntl.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

static int take(const char *path) {
    int fd = open(path, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    while (flock(fd, LOCK_EX))
        if (errno != EINTR) {
            close(fd);
            return -1;
        }
    return fd;
}

static int write_file(const char *path, const void *data, size_t n) {
    buf tmp = {0};
    puts_(&tmp, path);
    puts_(&tmp, ".XXXXXX");
    int fd = tmp.oom ? -1 : mkstemp(tmp.s); /* mode 0600 */
    int ok = fd >= 0 && write(fd, data, n) == (ssize_t)n;
    if (fd >= 0) {
        ok &= !close(fd);
        ok = ok && !rename(tmp.s, path);
        if (!ok) unlink(tmp.s);
    }
    free(tmp.s);
    return ok;
}

/* The file's name is derived from the full credentials with a random key kept beside it, so a wrong password can
 * never find someone else's session. */
int session_open(session_file *f, const char *path, const char *identity) {
    unsigned char key[32], id[16];
    buf name = {0}, file = {0}, lock_name = {0};
    int ok = 0;
    puts_(&file, path);
    puts_(&file, ".lock");
    int lock = file.oom ? -1 : take(file.s);
    if (lock < 0) goto done;
    file.n = strlen(path);
    puts_(&file, ".key");
    if (file.oom) goto done;
    int fd = open(file.s, O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        ok = read(fd, key, sizeof key) == sizeof key;
        close(fd);
    } else if (errno == ENOENT)
        ok = RAND_bytes(key, sizeof key) == 1 && write_file(file.s, key, sizeof key);
    session_unlock(lock);
    if (!ok || !PKCS5_PBKDF2_HMAC(identity, (int)strlen(identity), key, sizeof key, 20000, EVP_sha256(), sizeof id, id)) {
        ok = 0;
        goto done;
    }
    puts_(&name, path);
    puts_(&name, ".");
    for (size_t i = 0; i < sizeof id; i++) putf(&name, "%02x", id[i]);
    puts_(&lock_name, path);
    putf(&lock_name, ".lock%x", id[0] >> 4);
    f->path = name.s;
    f->lock_path = lock_name.s;
    ok = !name.oom && !lock_name.oom;
done:
    free(file.s);
    return ok;
}

char *session_load(const session_file *f) {
    FILE *in = fopen(f->path, "re");
    if (!in) return NULL;
    char data[4096];
    size_t n = fread(data, 1, sizeof data, in);
    fclose(in);
    return n && n < sizeof data ? copyn(data, n) : NULL;
}
void session_save(const session_file *f, const char *cookies) { (void)write_file(f->path, cookies, strlen(cookies)); }
void session_clear(const session_file *f) { unlink(f->path); }
int session_lock(const session_file *f) { return take(f->lock_path); }
void session_unlock(int lock) {
    if (lock >= 0) close(lock);
}
void session_free(session_file *f) {
    free(f->path);
    free(f->lock_path);
}
#endif
