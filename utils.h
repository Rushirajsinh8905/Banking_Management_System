#ifndef UTILS_H
#define UTILS_H

#include <stddef.h>
#include <stdio.h>

/* Socket I/O (EINTR-safe, SIGPIPE-safe, line based) */
void send_message(int sock, const char *msg);
int  read_input(int sock, char *buffer, int size);

/* Growable string buffer: build output while holding a lock, send it later */
typedef struct {
    char  *data;
    size_t len;
    size_t cap;
} StrBuf;

void sb_init(StrBuf *sb);
int  sb_appendf(StrBuf *sb, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
int  sb_puts(StrBuf *sb, const char *s);
void sb_free(StrBuf *sb);

/* ---------------------------------------------------------------------------
 * File I/O layer: ONLY system calls (open/read/write/fsync/rename/unlink),
 * no FILE*, fopen, fgets or fprintf anywhere in the project.
 * Record locking and record writes live in storage.c.
 * ------------------------------------------------------------------------- */

/* write() the whole buffer (retries on EINTR / partial writes). 0 = ok */
int  write_all(int fd, const void *buf, size_t len);

/* Console logging through write(2): one write() per message, thread-safe. */
void log_out(const char *fmt, ...) __attribute__((format(printf, 1, 2)));  /* stdout */
void log_err(const char *fmt, ...) __attribute__((format(printf, 1, 2)));  /* stderr */

/* Reads a whole file with open()+read() into memory and hands it out line by
 * line (a replacement for fopen()+fgets()).                                  */
typedef struct {
    char  *data;       /* malloc'd copy of the file, NUL-terminated */
    size_t len;
    size_t pos;
} LineReader;

int  lr_open(LineReader *lr, const char *path);   /* 0 = ok, -1 = cannot open  */
int  lr_from_fd(LineReader *lr, int fd);          /* read an already open fd   */
int  lr_next(LineReader *lr, char *line, size_t size);  /* 1 = line, 0 = end   */
void lr_close(LineReader *lr);

/* Misc helpers */
void trim_string(char *str);
void safe_copy(char *dst, const char *src, size_t size);
int  is_valid_field(const char *s);           /* non-empty, < FIELD_MAX, no commas */
void sanitize_free_text(char *s);             /* commas -> ';' for free text      */
int  parse_amount(const char *s, double *out, int allow_zero);
int  parse_int(const char *s, int *out);
void current_timestamp(char *buf, size_t size);
int  log_transaction(int cid, const char *type, double amt, double balance_after);  /* 0 = ok */

#endif
