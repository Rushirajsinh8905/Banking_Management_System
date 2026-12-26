#ifndef STORAGE_H
#define STORAGE_H

/* ---------------------------------------------------------------------------
 * Record-level storage layer (v4).
 *
 * v3 locked WHOLE FILES (a pthread rwlock per CSV file + an fcntl lock on the
 * whole file) and rewrote the complete file for every change.
 *
 * v4 locks RECORDS:
 *   - Every data file (except the append-only passbook) is a text file whose
 *     records all have the SAME fixed width (the line is padded with spaces up
 *     to rec_len bytes and ends with '\n').  The file therefore stays a normal
 *     CSV you can open in an editor, but record number k always starts at byte
 *     k * rec_len (record 0 is the header line).
 *   - A record is locked with an fcntl() BYTE-RANGE lock on exactly its bytes.
 *     We use "open file description" locks (F_OFD_SETLKW, Linux): unlike the
 *     classic POSIX locks they belong to the open() that created them and not to
 *     the process, so two THREADS that each open() the file really exclude each
 *     other.  Two operations on DIFFERENT records never wait for each other.
 *   - A record is changed in place with pwrite() + fsync(), not by rewriting the
 *     file.  Changes that touch more than one record (transfer, loan approval,
 *     promote/demote) go through a small redo journal (data/journal.log) so they
 *     are all-or-nothing even after a crash (see rec_commit / storage_init).
 *
 * LOCK RULES (they replace the v3 "file lock order"):
 *   1. Use ONE Table (one open fd) per file per operation.
 *   2. Look records up FIRST (lock-free snapshot), then lock the records, then
 *      re-read them under the lock (a record may have changed in between).
 *      Never take a snapshot of a table while you hold record locks on it.
 *   3. Inside one table: append-lock first, then record locks in ascending
 *      offset order.
 *   4. Between tables: LOANS < CUSTOMERS < EMPLOYEES < MANAGERS < ADMINS <
 *      TRANSACTIONS < FEEDBACK (the TableId order), except that move_staff uses
 *      "target append lock, then source record" for both directions (see admin.c).
 *   5. Never talk to the network while holding a lock.
 * ------------------------------------------------------------------------- */

#include <stddef.h>
#include <sys/types.h>
#include "utils.h"

typedef enum {
    TBL_LOANS = 0,
    TBL_CUSTOMERS,
    TBL_EMPLOYEES,
    TBL_MANAGERS,
    TBL_ADMINS,
    TBL_TRANSACTIONS,       /* append-only passbook, variable-length lines */
    TBL_FEEDBACK,
    TBL_COUNT
} TableId;

typedef struct {
    const char *path;
    const char *header;     /* header line without '\n' */
    size_t      rec_len;    /* fixed record width incl. '\n'; 0 = append-only text */
} TableDef;

typedef struct {
    int              fd;
    TableId          id;
    const TableDef  *def;
} Table;

/* The "append lock" is a one-byte lock far beyond any real file offset. It
 * serialises everything that adds a record or needs a table-wide uniqueness
 * guarantee (next id, duplicate username). */
#define APPEND_LOCK_OFF   ((off_t)1 << 40)
#define REC_BUF_MAX       320
#define REC_MAX_WRITES    4

const TableDef *tbl_def(TableId id);
int   tbl_open(Table *t, TableId id);            /* 0 ok, -1 cannot open        */
void  tbl_close(Table *t);                       /* also drops all its locks    */
off_t tbl_end(Table *t);                         /* file size = offset of next record */

/* Byte-range locks (all block until granted; return 0 ok, -1 error). */
int   tbl_lock_rec(Table *t, off_t off, int exclusive);
void  tbl_unlock_rec(Table *t, off_t off);
int   tbl_lock_append(Table *t);
void  tbl_unlock_append(Table *t);
/* Read the whole table into `lr` WITHOUT locking any record (so a lookup never
 * waits for someone else's record). It only waits for an appender in progress
 * (shared lock on the one-byte append lock) so a half-written new row is never
 * seen. Callers that act on a row re-read it under the record lock; listings
 * re-read each row under a shared record lock (see row_next in records.c).
 * include_append=0: the caller itself holds the append lock. */
int   tbl_snapshot(Table *t, LineReader *lr, int include_append);
int   tbl_load(Table *t, LineReader *lr);          /* = tbl_snapshot(.., 1) */
/* Read one record (padding and newline removed). 1 ok, 0 past end, -1 error. */
int   tbl_read_rec(Table *t, off_t off, char *line, size_t size);
/* Highest id (absolute value) in the first column + 1. Call it while holding the
 * append lock (that is what makes the id unique). */
int   tbl_next_id(Table *t);
/* Append one text line to the passbook (takes the append lock itself). */
int   tbl_append_text(Table *t, const char *line);

/* One record to be written. */
typedef struct {
    Table *t;
    off_t  off;
    char   buf[REC_BUF_MAX];
    size_t len;
} RecWrite;

/* Pad `line` (a trailing '\n' is ignored) to the table's record width. -1 if too long. */
int   rec_set(RecWrite *w, Table *t, off_t off, const char *line);
/* Write 1..REC_MAX_WRITES records so that all of them (or none) survive a crash.
 * The caller holds the record locks (and the append lock for new records). */
int   rec_commit(RecWrite *w, int n);

/* Start-up: create/normalise data files to the fixed layout, replay unfinished
 * journal entries, open the journal. Call once, before accepting clients. */
int   storage_init(void);
void  storage_close(void);

#endif
