/* Keeps a 4D session cookie between processes. Internal. */
#ifndef ORDA_SESSION_H
#define ORDA_SESSION_H

typedef struct {
    char *path, *lock_path;
} session_file;

/* identity names the server and the full credentials. Returns 0 on failure, with errno set. */
int session_open(session_file *f, const char *path, const char *identity);
char *session_load(const session_file *f); /* NULL if there is none */
void session_save(const session_file *f, const char *cookies);
void session_clear(const session_file *f);
int session_lock(const session_file *f); /* held while logging in; -1 on failure */
void session_unlock(int lock);
void session_free(session_file *f);

#endif
