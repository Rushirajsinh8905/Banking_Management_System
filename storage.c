#define _GNU_SOURCE
#include "storage.h"
#include "common.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#ifndef F_OFD_SETLKW
#error "Open file description locks (F_OFD_SETLKW) are required: build on Linux (kernel >= 3.15)."
#endif

#define JOURNAL_PATH DATA_DIR "/journal.log"

/* Record widths (bytes, including the final '\n'). Chosen so that the longest
 * possible row of each file fits: see the field limits in common.h. */
static const TableDef defs[TBL_COUNT] = {
    [TBL_LOANS]        = { DATA_DIR "/loans.csv",        "loan_id,customer_id,amount,loan_type,tenure,status,assigned_employee", 128 },
    [TBL_CUSTOMERS]    = { DATA_DIR "/customers.csv",    "id,username,password,balance,active", 160 },
    [TBL_EMPLOYEES]    = { DATA_DIR "/employees.csv",    "id,username,password", 128 },
    [TBL_MANAGERS]     = { DATA_DIR "/managers.csv",     "id,username,password", 128 },
    [TBL_ADMINS]       = { DATA_DIR "/admins.csv",       "id,username,password", 128 },
    [TBL_TRANSACTIONS] = { DATA_DIR "/transactions.csv", "customer_id,type,amount,balance_after,timestamp", 0 },
    [TBL_FEEDBACK]     = { DATA_DIR "/feedback.csv",     "feedback_id,customer_id,message,reviewed", 288 },
};

const TableDef *tbl_def(TableId id) { return &defs[id]; }

/* ------------------------------------------------------------------------- */
/* Open / close                                                              */
/* ------------------------------------------------------------------------- */
int tbl_open(Table *t, TableId id) {
    t->id = id;
    t->def = &defs[id];
    t->fd = open(t->def->path, O_RDWR);
    return t->fd == -1 ? -1 : 0;
}

void tbl_close(Table *t) {
    if (t->fd != -1) close(t->fd);     /* closing the descriptor releases its locks */
    t->fd = -1;
}

off_t tbl_end(Table *t) {
    struct stat st;
    if (fstat(t->fd, &st) != 0) return -1;
    return st.st_size;
}

/* ------------------------------------------------------------------------- */
/* Byte-range locks (open file description locks)                            */
/* ------------------------------------------------------------------------- */
static int range_lock(int fd, short type, off_t start, off_t len) {
    struct flock fl;
    memset(&fl, 0, sizeof(fl));
    fl.l_type = type;
    fl.l_whence = SEEK_SET;
    fl.l_start = start;
    fl.l_len = len;
    fl.l_pid = 0;                                   /* required for OFD locks */
    while (fcntl(fd, F_OFD_SETLKW, &fl) == -1) {
        if (errno == EINTR) continue;
        log_err("[lock] fcntl(F_OFD_SETLKW): %s\n", strerror(errno));
        return -1;
    }
    return 0;
}

static void range_unlock(int fd, off_t start, off_t len) {
    struct flock fl;
    memset(&fl, 0, sizeof(fl));
    fl.l_type = F_UNLCK;
    fl.l_whence = SEEK_SET;
    fl.l_start = start;
    fl.l_len = len;
    fl.l_pid = 0;
    if (fcntl(fd, F_OFD_SETLK, &fl) == -1) log_err("[lock] unlock: %s\n", strerror(errno));
}

int tbl_lock_rec(Table *t, off_t off, int exclusive) {
    return range_lock(t->fd, exclusive ? F_WRLCK : F_RDLCK, off, (off_t)t->def->rec_len);
}
void tbl_unlock_rec(Table *t, off_t off) { range_unlock(t->fd, off, (off_t)t->def->rec_len); }

int  tbl_lock_append(Table *t)   { return range_lock(t->fd, F_WRLCK, APPEND_LOCK_OFF, 1); }
void tbl_unlock_append(Table *t) { range_unlock(t->fd, APPEND_LOCK_OFF, 1); }


/* ------------------------------------------------------------------------- */
/* Reading                                                                   */
/* ------------------------------------------------------------------------- */
int tbl_snapshot(Table *t, LineReader *lr, int include_append) {
    if (include_append && range_lock(t->fd, F_RDLCK, APPEND_LOCK_OFF, 1) != 0) return -1;
    int rc = lr_from_fd(lr, t->fd);
    if (include_append) range_unlock(t->fd, APPEND_LOCK_OFF, 1);
    return rc;
}
int tbl_load(Table *t, LineReader *lr) { return tbl_snapshot(t, lr, 1); }

int tbl_read_rec(Table *t, off_t off, char *line, size_t size) {
    size_t rl = t->def->rec_len;
    char tmp[REC_BUF_MAX];
    if (rl == 0 || rl > sizeof(tmp) || size == 0) return -1;

    ssize_t n;
    do { n = pread(t->fd, tmp, rl, off); } while (n == -1 && errno == EINTR);
    if (n == 0) return 0;
    if (n < 0 || (size_t)n < rl) return -1;

    size_t len = rl;
    while (len > 0 && (tmp[len - 1] == '\n' || tmp[len - 1] == ' ' || tmp[len - 1] == '\r')) len--;
    if (len >= size) len = size - 1;
    memcpy(line, tmp, len);
    line[len] = '\0';
    return 1;
}

int tbl_next_id(Table *t) {
    LineReader lr;
    if (tbl_snapshot(t, &lr, 0) != 0) return -1;     /* caller holds the append lock */

    char line[REC_BUF_MAX];
    int max_id = 0;
    if (lr_next(&lr, line, sizeof(line))) {                   /* header */
        while (lr_next(&lr, line, sizeof(line))) {
            int id;
            if (sscanf(line, "%d", &id) == 1) {
                if (id < 0) id = -id;                         /* tombstone "-<id>" keeps its id reserved */
                if (id > max_id) max_id = id;
            }
        }
    }
    lr_close(&lr);
    return max_id + 1;
}

int tbl_append_text(Table *t, const char *line) {
    if (tbl_lock_append(t) != 0) return -1;
    off_t end = tbl_end(t);
    int rc = -1;
    if (end >= 0) {
        size_t len = strlen(line);
        size_t done = 0;
        rc = 0;
        while (done < len) {
            ssize_t w = pwrite(t->fd, line + done, len - done, end + (off_t)done);
            if (w == -1) { if (errno == EINTR) continue; rc = -1; break; }
            done += (size_t)w;
        }
        if (rc == 0 && fsync(t->fd) != 0) rc = -1;
    }
    tbl_unlock_append(t);
    return rc;
}

/* ------------------------------------------------------------------------- */
/* Writing: padded records + redo journal                                    */
/* ------------------------------------------------------------------------- */
int rec_set(RecWrite *w, Table *t, off_t off, const char *line) {
    size_t rl = t->def->rec_len;
    size_t n = strlen(line);
    if (rl == 0 || rl > sizeof(w->buf)) return -1;
    while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) n--;
    if (n > rl - 1) return -1;                      /* does not fit: refuse, never truncate */

    memcpy(w->buf, line, n);
    memset(w->buf + n, ' ', rl - 1 - n);
    w->buf[rl - 1] = '\n';
    w->t = t;
    w->off = off;
    w->len = rl;
    return 0;
}

static int jfd = -1;
/* v4.1: journal appends are serialised so that two entries can never interleave,
 * even if write() ever returns a partial count. (fsync happens outside the mutex.) */
static pthread_mutex_t jmtx = PTHREAD_MUTEX_INITIALIZER;
/* v4.1: set when a commit ends in an UNCERTAIN state (journal entry durable or partly
 * applied, but the caller was told "error"). From then on no further change is accepted:
 * a later commit on the same row would be overwritten by the replay of the older entry at
 * the next start. Restarting the server runs recovery and clears the condition. */
static atomic_int storage_broken = 0;

static int jappend(const char *p, size_t len) {
    pthread_mutex_lock(&jmtx);
    int r = write_all(jfd, p, len);
    pthread_mutex_unlock(&jmtx);
    return r;
}
static atomic_uint jseq = 0;

static int pwrite_all(int fd, const char *p, size_t len, off_t off) {
    size_t done = 0;
    while (done < len) {
        ssize_t w = pwrite(fd, p + done, len - done, off + (off_t)done);
        if (w == -1) { if (errno == EINTR) continue; return -1; }
        done += (size_t)w;
    }
    return 0;
}

int rec_commit(RecWrite *w, int n) {
    if (jfd == -1 || n < 1 || n > REC_MAX_WRITES) return -1;
    if (atomic_load(&storage_broken)) {
        log_err("[ALERT] storage is in fail-stop mode (earlier uncertain commit); restart the server to recover\n");
        return -1;
    }

    unsigned id = atomic_fetch_add(&jseq, 1) + 1;

    /* 1. Write the whole intention as ONE journal entry and make it durable. */
    size_t cap = 96;
    for (int i = 0; i < n; i++) cap += 64 + w[i].len;
    char *e = malloc(cap);
    if (!e) return -1;
    size_t p = (size_t)snprintf(e, cap, "TX %u %d\n", id, n);
    for (int i = 0; i < n; i++) {
        p += (size_t)snprintf(e + p, cap - p, "W %d %lld %zu\n", (int)w[i].t->id, (long long)w[i].off, w[i].len);
        memcpy(e + p, w[i].buf, w[i].len);
        p += w[i].len;
    }
    p += (size_t)snprintf(e + p, cap - p, "END %u\n", id);
    int ok = (jappend(e, p) == 0 && fsync(jfd) == 0);
    free(e);
    if (!ok) { atomic_store(&storage_broken, 1); return -1; }   /* entry may or may not be durable */

    /* 2. Apply the writes in place. */
    for (int i = 0; i < n; i++) {
        if (pwrite_all(w[i].t->fd, w[i].buf, w[i].len, w[i].off) != 0) {
            /* v4.2: even a failure on the FIRST write does not prove that nothing changed:
             * pwrite() may already have stored part of the row. The entry is durable, so
             * it is NOT marked DONE: recovery finishes it at the next start, and until then
             * no other change is accepted (fail-stop). */
            log_err("[ALERT] write failed in journal entry %u (write %d of %d); it will be completed at the next start\n", id, i + 1, n);
            atomic_store(&storage_broken, 1);
            return -1;
        }
    }
    for (int i = 0; i < n; i++) {
        int seen = 0;
        for (int j = 0; j < i; j++) if (w[j].t->fd == w[i].t->fd) seen = 1;
        if (!seen && fsync(w[i].t->fd) != 0) {
            log_err("[ALERT] fsync failed for journal entry %u\n", id);
            atomic_store(&storage_broken, 1);
            return -1;
        }
    }

    /* 3. Mark the entry finished (durable before the caller releases its locks). */
    char d[48];
    int dl = snprintf(d, sizeof(d), "DONE %u\n", id);
    if (jappend(d, (size_t)dl) != 0 || fsync(jfd) != 0) { atomic_store(&storage_broken, 1); return -1; }
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Start-up: normalise files, recover the journal                            */
/* ------------------------------------------------------------------------- */
static void fsync_dir(void) {
    int d = open(DATA_DIR, O_RDONLY);
    if (d != -1) { fsync(d); close(d); }
}

static int write_new_file(const char *path, const char *data, size_t len) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd == -1) return -1;
    int ok = (len == 0 || write_all(fd, data, len) == 0) && fsync(fd) == 0;
    if (close(fd) != 0) ok = 0;
    if (ok && rename(tmp, path) != 0) ok = 0;
    if (!ok) { unlink(tmp); return -1; }
    fsync_dir();
    return 0;
}

static void pad_line(StrBuf *out, const char *line, size_t rl) {
    size_t n = strlen(line);
    sb_appendf(out, "%s", line);
    for (size_t i = n; i + 1 < rl; i++) sb_puts(out, " ");
    sb_puts(out, "\n");
}

/* Make sure `def` exists and every line has exactly rec_len bytes. Files created
 * by `make setup` or edited by hand are plain CSV: they are converted once. */
static int normalise(const TableDef *def) {
    LineReader lr;
    StrBuf out;
    sb_init(&out);

    errno = 0;
    int have = (lr_open(&lr, def->path) == 0);
    if (!have) {
        /* v4.1: only a MISSING file may be created from scratch. Any other failure
         * (I/O error, not a regular file, out of memory) must stop start-up, otherwise
         * the data would be silently replaced by an empty table. */
        if (errno != ENOENT) return -1;
        memset(&lr, 0, sizeof(lr));
    }

    if (def->rec_len == 0) {                        /* passbook: only make sure it exists */
        lr_close(&lr);
        sb_free(&out);
        if (have) return 0;
        char h[160];
        int n = snprintf(h, sizeof(h), "%s\n", def->header);
        return write_new_file(def->path, h, (size_t)n);
    }

    size_t rl = def->rec_len;
    pad_line(&out, def->header, rl);

    char line[1024];
    int first = 1, rejected = 0;
    while (have && lr_next(&lr, line, sizeof(line))) {
        if (first) { first = 0; continue; }         /* old header: replaced by ours */
        trim_string(line);
        if (!line[0]) continue;
        if (strlen(line) > rl - 1) {                /* cannot fit: keep it aside, never lose it silently */
            char rp[256];
            snprintf(rp, sizeof(rp), "%s.rejected", def->path);
            int rfd = open(rp, O_WRONLY | O_CREAT | O_APPEND, 0644);
            if (rfd != -1) { write_all(rfd, line, strlen(line)); write_all(rfd, "\n", 1); close(rfd); }
            rejected++;
            continue;
        }
        pad_line(&out, line, rl);
    }

    int same = have && out.len == lr.len && lr.data && memcmp(out.data, lr.data, out.len) == 0;
    int rc = 0;
    if (!same) rc = write_new_file(def->path, out.data, out.len);
    if (rejected) log_err("[storage] %d row(s) of %s were too long for the record layout; copied to %s.rejected\n", rejected, def->path, def->path);
    lr_close(&lr);
    sb_free(&out);
    return rc;
}

typedef struct { int tbl; long long off; size_t len; const char *bytes; } JW;
typedef struct { unsigned id; int n; JW w[REC_MAX_WRITES]; } JTx;

static const char *line_end(const char *p, const char *end) {
    while (p < end && *p != '\n') p++;
    return p;
}

/* Parses one "TX ... END" entry at p. Returns the position after it, or NULL. */
/* *st: 0 = parsed, 1 = incomplete (torn tail: data ended), 2 = INVALID (complete but malformed) */
static const char *parse_tx(const char *p, const char *end, JTx *tx, int *st) {
    *st = 0;
    unsigned id; int n, used = 0;
    const char *le = line_end(p, end);
    if (le >= end) { *st = 1; return NULL; }
    char hdr[64];
    size_t hl = (size_t)(le - p);
    if (hl >= sizeof(hdr)) { *st = 2; return NULL; }
    memcpy(hdr, p, hl); hdr[hl] = '\0';
    if (sscanf(hdr, "TX %u %d%n", &id, &n, &used) < 2 || n < 1 || n > REC_MAX_WRITES) { *st = 2; return NULL; }
    tx->id = id; tx->n = n;
    p = le + 1;
    for (int i = 0; i < n; i++) {
        le = line_end(p, end);
        if (le >= end) { *st = 1; return NULL; }
        hl = (size_t)(le - p);
        if (hl >= sizeof(hdr)) { *st = 2; return NULL; }
        memcpy(hdr, p, hl); hdr[hl] = '\0';
        int tb; long long off; size_t len;
        if (sscanf(hdr, "W %d %lld %zu", &tb, &off, &len) != 3 || tb < 0 || tb >= TBL_COUNT || len == 0 || len > REC_BUF_MAX) { *st = 2; return NULL; }
        p = le + 1;
        if ((size_t)(end - p) < len) { *st = 1; return NULL; }
        tx->w[i].tbl = tb; tx->w[i].off = off; tx->w[i].len = len; tx->w[i].bytes = p;
        p += len;
    }
    le = line_end(p, end);
    if (le >= end) { *st = 1; return NULL; }
    hl = (size_t)(le - p);
    if (hl >= sizeof(hdr)) { *st = 2; return NULL; }
    memcpy(hdr, p, hl); hdr[hl] = '\0';
    unsigned eid;
    if (sscanf(hdr, "END %u", &eid) != 1 || eid != id) { *st = 2; return NULL; }
    return le + 1;
}

static int recover_journal(void) {
    LineReader lr;
    errno = 0;
    if (lr_open(&lr, JOURNAL_PATH) != 0) {
        if (errno == ENOENT) return 0;                  /* no journal: nothing to do */
        log_err("[recovery] cannot read %s: %s (journal kept, start-up aborted)\n", JOURNAL_PATH, strerror(errno));
        return -1;                                      /* v4.1: unreadable != empty */
    }

    const char *d = lr.data, *end = lr.data + lr.len, *p = d;
    unsigned max_id = 0;
    size_t cap = 64, cnt = 0;
    JTx *txs = malloc(cap * sizeof(JTx));
    unsigned *done = malloc(cap * sizeof(unsigned));
    size_t dcap = 64, dcnt = 0;
    done = realloc(done, dcap * sizeof(unsigned));
    if (!txs || !done) { free(txs); free(done); lr_close(&lr); return -1; }

    while (p < end) {
        JTx tx;
        const char *q;
        unsigned did;
        if (end - p >= 3 && memcmp(p, "TX ", 3) == 0) {
            int st = 0;
            q = parse_tx(p, end, &tx, &st);
            if (q != NULL) {
                if (cnt == cap) { cap *= 2; txs = realloc(txs, cap * sizeof(JTx)); if (!txs) return -1; }
                txs[cnt++] = tx;
                if (tx.id > max_id) max_id = tx.id;
                p = q;
                continue;
            }
            if (st == 2) {
                /* v4.2: a COMPLETE entry that makes no sense is corruption, not a torn tail */
                log_err("[recovery] malformed journal entry (invalid table, width or marker); journal kept, start-up aborted\n");
                free(txs); free(done); lr_close(&lr);
                return -1;
            }
        }
        if (end - p >= 5 && memcmp(p, "DONE ", 5) == 0) {
            /* v4.4: a completion marker counts only if it is EXACTLY "DONE <digits>\n".
             * - no newline before the end of the file: the marker is torn (crash while writing
             *   "DONE 10" can leave "DONE 1"); it is ignored, the entry stays unfinished;
             * - a complete line with anything else on it is corruption: abort, keep the journal. */
            const char *nl = memchr(p, '\n', (size_t)(end - p));
            if (!nl) break;                                      /* torn marker at the very end */
            const char *q2 = p + 5;
            unsigned long long v = 0;
            int nd = 0;
            while (q2 < nl && *q2 >= '0' && *q2 <= '9' && nd < 10) { v = v * 10 + (unsigned)(*q2 - '0'); q2++; nd++; }
            if (nd == 0 || q2 != nl || v > 0xFFFFFFFFULL) {
                log_err("[recovery] malformed completion marker in the journal; journal kept, start-up aborted\n");
                free(txs); free(done); lr_close(&lr);
                return -1;
            }
            did = (unsigned)v;
            if (dcnt == dcap) { dcap *= 2; done = realloc(done, dcap * sizeof(unsigned)); if (!done) return -1; }
            done[dcnt++] = did;
        }
        /* skip to the next line start (also resynchronises after a torn entry) */
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        if (!nl) break;
        p = nl + 1;
    }

    int replayed = 0, failed = 0;

    /* v4.2: an UNFINISHED entry followed (in journal order) by a FINISHED entry on the same
     * row cannot be replayed safely: the older row image would overwrite the newer data.
     * Normal operation cannot produce this (rows stay locked until DONE, and a failed
     * commit freezes all changes), so it means damage: stop and keep the journal. */
    /* v4.4: check the table / width / offset-alignment of EVERY unfinished entry first, so a
     * bad entry stops start-up before an earlier good one has been applied. (The
     * "not past the end of the file" check needs the file size after earlier replays and
     * therefore still happens entry by entry below.) */
    for (size_t i = 0; i < cnt && !failed; i++) {
        int fin0 = 0;
        for (size_t j = 0; j < dcnt; j++) if (done[j] == txs[i].id) { fin0 = 1; break; }
        if (fin0) continue;
        for (int k = 0; k < txs[i].n; k++) {
            const TableDef *td = &defs[txs[i].w[k].tbl];
            if (td->rec_len == 0 || txs[i].w[k].len != td->rec_len || txs[i].w[k].off <= 0 ||
                (size_t)txs[i].w[k].off % td->rec_len != 0) {
                log_err("[recovery] entry %u has an invalid write (table/offset/length); nothing applied, journal kept\n", txs[i].id);
                failed = 1;
                break;
            }
        }
    }
    if (failed) { free(txs); free(done); lr_close(&lr); return -1; }

    for (size_t i = 0; i < cnt && !failed; i++) {
        int fin_i = 0;
        for (size_t j = 0; j < dcnt; j++) if (done[j] == txs[i].id) { fin_i = 1; break; }
        if (fin_i) continue;
        for (size_t k = i + 1; k < cnt && !failed; k++) {
            int fin_k = 0;
            for (size_t j = 0; j < dcnt; j++) if (done[j] == txs[k].id) { fin_k = 1; break; }
            if (!fin_k) continue;
            for (int a2 = 0; a2 < txs[i].n && !failed; a2++)
                for (int b2 = 0; b2 < txs[k].n; b2++)
                    if (txs[i].w[a2].tbl == txs[k].w[b2].tbl && txs[i].w[a2].off == txs[k].w[b2].off) {
                        log_err("[recovery] unfinished entry %u is older than finished entry %u on the same row; refusing to replay (journal kept)\n", txs[i].id, txs[k].id);
                        failed = 1;
                        break;
                    }
        }
    }
    if (failed) { free(txs); free(done); lr_close(&lr); return -1; }

    for (size_t i = 0; i < cnt; i++) {
        int is_done = 0;
        for (size_t j = 0; j < dcnt; j++) if (done[j] == txs[i].id) { is_done = 1; break; }
        if (is_done) continue;
        /* v4.1: refuse to apply an entry whose writes do not fit the table layout */
        int bad = 0;
        for (int k = 0; k < txs[i].n && !bad; k++) {
            const TableDef *td = &defs[txs[i].w[k].tbl];
            struct stat st;
            if (td->rec_len == 0 || txs[i].w[k].len != td->rec_len || txs[i].w[k].off <= 0 ||
                (size_t)txs[i].w[k].off % td->rec_len != 0 || stat(td->path, &st) != 0 ||
                (off_t)txs[i].w[k].off > st.st_size) bad = 1;
        }
        if (bad) {
            log_err("[recovery] entry %u has an invalid write (table/offset/length); not applied\n", txs[i].id);
            failed = 1;
            break;
        }
        for (int k = 0; k < txs[i].n; k++) {
            int fd = open(defs[txs[i].w[k].tbl].path, O_RDWR);
            if (fd == -1) { log_err("[recovery] cannot open %s\n", defs[txs[i].w[k].tbl].path); failed = 1; continue; }
            if (pwrite_all(fd, txs[i].w[k].bytes, txs[i].w[k].len, (off_t)txs[i].w[k].off) != 0 || fsync(fd) != 0) {
                log_err("[recovery] write failed for entry %u\n", txs[i].id);
                failed = 1;
            }
            close(fd);
        }
        replayed++;
    }
    if (replayed > 0) log_out("[recovery] completed %d unfinished change(s) from the journal\n", replayed);

    free(txs); free(done);
    lr_close(&lr);
    if (failed) {
        /* v4.1: keep the journal. Emptying it now would silently lose a change that
         * could still be completed at the next start. */
        log_err("[recovery] FAILED: journal preserved, server will not start\n");
        return -1;
    }
    return 0;
}

int storage_init(void) {
    mkdir(DATA_DIR, 0755);
    for (int i = 0; i < TBL_COUNT; i++) {
        if (normalise(&defs[i]) != 0) {
            log_err("[storage] cannot prepare %s: %s\n", defs[i].path, strerror(errno));
            return -1;
        }
    }
    if (recover_journal() != 0) return -1;

    /* The journal is empty from now on (everything in it was applied or discarded). */
    jfd = open(JOURNAL_PATH, O_WRONLY | O_CREAT | O_TRUNC | O_APPEND, 0644);
    if (jfd == -1) {
        log_err("[storage] cannot open %s: %s\n", JOURNAL_PATH, strerror(errno));
        return -1;
    }
    fsync(jfd);
    fsync_dir();
    return 0;
}

void storage_close(void) {
    if (jfd != -1) close(jfd);
    jfd = -1;
}
