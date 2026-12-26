#include "records.h"
#include "storage.h"

#include <stdio.h>
#include <string.h>

int role_is_valid(int role) {
    return role >= ROLE_CUSTOMER && role <= ROLE_ADMIN;
}

const char *role_name(int role) {
    switch (role) {
        case ROLE_CUSTOMER: return "Customer";
        case ROLE_EMPLOYEE: return "Employee";
        case ROLE_MANAGER:  return "Manager";
        case ROLE_ADMIN:    return "Admin";
        default:            return "Unknown";
    }
}

TableId role_tbl(int role) {
    switch (role) {
        case ROLE_CUSTOMER: return TBL_CUSTOMERS;
        case ROLE_EMPLOYEE: return TBL_EMPLOYEES;
        case ROLE_MANAGER:  return TBL_MANAGERS;
        default:            return TBL_ADMINS;
    }
}

/* String literals -> immutable -> thread-safe (the old get_csv_path() used a
 * shared static buffer that two threads could overwrite at the same time). */
const char *role_csv_path(int role) {
    switch (role) {
        case ROLE_CUSTOMER: return CUSTOMERS_CSV;
        case ROLE_EMPLOYEE: return EMPLOYEES_CSV;
        case ROLE_MANAGER:  return MANAGERS_CSV;
        default:            return ADMINS_CSV;
    }
}

int parse_account_line(int role, const char *line, AccountRecord *r) {
    memset(r, 0, sizeof(*r));

    if (role == ROLE_CUSTOMER) {
        if (sscanf(line, "%d,%49[^,],%49[^,],%lf,%d",
                   &r->id, r->username, r->password, &r->balance, &r->active) != 5)
            return 0;
    } else {
        if (sscanf(line, "%d,%49[^,],%49[^\n]", &r->id, r->username, r->password) != 3)
            return 0;
        r->active = 1;
    }
    trim_string(r->username);
    trim_string(r->password);
    return 1;
}

void format_account_line(int role, char *buf, size_t size, const AccountRecord *r) {
    if (role == ROLE_CUSTOMER)
        snprintf(buf, size, "%d,%s,%s,%.2f,%d\n", r->id, r->username, r->password, r->balance, r->active);
    else
        snprintf(buf, size, "%d,%s,%s\n", r->id, r->username, r->password);
}

int parse_loan_line(const char *line, LoanRecord *l) {
    memset(l, 0, sizeof(*l));
    if (sscanf(line, "%d,%d,%lf,%19[^,],%d,%19[^,],%19[^\n]",
               &l->loan_id, &l->customer_id, &l->amount, l->type,
               &l->tenure, l->status, l->assigned) != 7)
        return 0;
    trim_string(l->type);
    trim_string(l->status);
    trim_string(l->assigned);
    return 1;
}

void format_loan_line(char *buf, size_t size, const LoanRecord *l) {
    snprintf(buf, size, "%d,%d,%.2f,%s,%d,%s,%s\n", l->loan_id, l->customer_id, l->amount,
             l->type, l->tenure, l->status, l->assigned);
}


/* message may (in old data) contain commas, so: id,cid,<message...>,reviewed
 * -> the reviewed flag is whatever follows the LAST comma. */
int parse_feedback_line(const char *line, FeedbackRecord *f) {
    memset(f, 0, sizeof(*f));
    int consumed = 0;
    if (sscanf(line, "%d,%d,%n", &f->id, &f->customer_id, &consumed) < 2 || consumed == 0)
        return 0;

    const char *msg = line + consumed;
    const char *last = strrchr(msg, ',');
    if (!last) return 0;

    size_t mlen = (size_t)(last - msg);
    if (mlen >= sizeof(f->message)) mlen = sizeof(f->message) - 1;
    memcpy(f->message, msg, mlen);
    f->message[mlen] = '\0';
    trim_string(f->message);
    f->reviewed = (last[1] == '1');
    return 1;
}

void format_feedback_line(char *buf, size_t size, const FeedbackRecord *f) {
    char msg[256];
    safe_copy(msg, f->message, sizeof(msg));
    sanitize_free_text(msg);
    snprintf(buf, size, "%d,%d,%s,%d\n", f->id, f->customer_id, msg, f->reviewed ? 1 : 0);
}


/* ========================================================================= *
 * Record-level access (v4). See storage.h for the locking rules.
 * ========================================================================= */

typedef enum { K_ACCOUNT, K_LOAN, K_FEEDBACK } Kind;

/* Looks a record up in a lock-free snapshot (never waits for locked records). Row 0 is the header; record k
 * starts at byte k * rec_len. Tombstoned rows ("-<id>") do not parse -> skipped. */
static int kind_find(Table *t, Kind k, int role, int id, const char *username,
                     int include_append, void *out, off_t *off) {
    LineReader lr;
    if (tbl_snapshot(t, &lr, include_append) != 0) return -1;

    char line[REC_BUF_MAX];
    int found = 0;
    long row = 0;
    while (lr_next(&lr, line, sizeof(line))) {
        long this_row = row++;
        if (this_row == 0) continue;                   /* header */
        trim_string(line);
        int match = 0;
        if (k == K_ACCOUNT) {
            AccountRecord r;
            if (parse_account_line(role, line, &r) &&
                (username ? strcmp(r.username, username) == 0 : r.id == id)) {
                match = 1;
                if (out) *(AccountRecord *)out = r;
            }
        } else if (k == K_LOAN) {
            LoanRecord l;
            if (parse_loan_line(line, &l) && l.loan_id == id) {
                match = 1;
                if (out) *(LoanRecord *)out = l;
            }
        } else {
            FeedbackRecord f;
            if (parse_feedback_line(line, &f) && f.id == id) {
                match = 1;
                if (out) *(FeedbackRecord *)out = f;
            }
        }
        if (match) {
            if (off) *off = (off_t)this_row * (off_t)t->def->rec_len;
            found = 1;
            break;
        }
    }
    lr_close(&lr);
    return found;
}

/* Exclusive-lock the record at `off` and re-read it: it may have been changed
 * (or tombstoned) between the lookup and the lock. 1 = locked and valid,
 * 0 = gone/changed id (lock released), -1 = error (lock released). */
static int kind_lock(Table *t, Kind k, int role, off_t off, int id, void *out) {
    if (tbl_lock_rec(t, off, 1) != 0) return -1;
    char line[REC_BUF_MAX];
    int rc = tbl_read_rec(t, off, line, sizeof(line));
    int ok = 0;
    if (rc == 1) {
        if (k == K_ACCOUNT) {
            AccountRecord r;
            if (parse_account_line(role, line, &r) && r.id == id) { ok = 1; *(AccountRecord *)out = r; }
        } else if (k == K_LOAN) {
            LoanRecord l;
            if (parse_loan_line(line, &l) && l.loan_id == id) { ok = 1; *(LoanRecord *)out = l; }
        } else {
            FeedbackRecord f;
            if (parse_feedback_line(line, &f) && f.id == id) { ok = 1; *(FeedbackRecord *)out = f; }
        }
    }
    if (ok) return 1;
    tbl_unlock_rec(t, off);
    return rc < 0 ? -1 : 0;
}

int acct_find(Table *t, int role, int id, AccountRecord *out, off_t *off) {
    return kind_find(t, K_ACCOUNT, role, id, NULL, 1, out, off);
}
/* Same as acct_find, for callers that already hold the table's append lock. */
int acct_find_ap(Table *t, int role, int id, AccountRecord *out, off_t *off) {
    return kind_find(t, K_ACCOUNT, role, id, NULL, 0, out, off);
}
int acct_find_name(Table *t, int role, const char *username, AccountRecord *out, off_t *off) {
    return kind_find(t, K_ACCOUNT, role, 0, username, 1, out, off);
}
int acct_lock(Table *t, int role, off_t off, int id, AccountRecord *out) {
    return kind_lock(t, K_ACCOUNT, role, off, id, out);
}
int acct_stage(RecWrite *w, Table *t, int role, off_t off, const AccountRecord *r) {
    char line[REC_BUF_MAX];
    format_account_line(role, line, sizeof(line), r);
    return rec_set(w, t, off, line);
}

int acct_peek_id(int role, int id, AccountRecord *out) {
    Table t;
    if (tbl_open(&t, role_tbl(role)) != 0) return -1;
    int rc = acct_find(&t, role, id, out, NULL);
    tbl_close(&t);
    return rc;
}
int acct_peek_name(int role, const char *username, AccountRecord *out) {
    Table t;
    if (tbl_open(&t, role_tbl(role)) != 0) return -1;
    int rc = acct_find_name(&t, role, username, out, NULL);
    tbl_close(&t);
    return rc;
}

/* Tombstone: the row keeps its id (as "-<id>"), so ids are never reused. */
int rec_stage_tombstone(RecWrite *w, Table *t, off_t off, int id) {
    char line[32];
    snprintf(line, sizeof(line), "-%d", id);
    return rec_set(w, t, off, line);
}

/* Append lock + duplicate-username check + next id + write, as one step. */
int acct_create(int role, AccountRecord *r) {
    Table t;
    if (tbl_open(&t, role_tbl(role)) != 0) return -1;
    if (tbl_lock_append(&t) != 0) { tbl_close(&t); return -1; }

    int rc;
    int dup = kind_find(&t, K_ACCOUNT, role, 0, r->username, 0, NULL, NULL);
    if (dup < 0) rc = -1;
    else if (dup == 1) rc = 0;
    else {
        int nid = tbl_next_id(&t);
        off_t end = tbl_end(&t);
        RecWrite w;
        r->id = nid;
        rc = (nid > 0 && end >= 0 && acct_stage(&w, &t, role, end, r) == 0 && rec_commit(&w, 1) == 0) ? 1 : -1;
    }
    tbl_unlock_append(&t);
    tbl_close(&t);
    return rc;
}

/* Username change: the append lock makes "is the name free?" + "rename" one
 * step with respect to account creation and other renames. */
int acct_rename_check(Table *t, int role, const char *username, int self_id) {
    AccountRecord other;
    int f = kind_find(t, K_ACCOUNT, role, 0, username, 0, &other, NULL);
    if (f < 0) return -1;
    return (f == 1 && other.id != self_id) ? 1 : 0;      /* 1 = taken by someone else */
}

int loan_find(Table *t, int lid, LoanRecord *out, off_t *off) {
    return kind_find(t, K_LOAN, 0, lid, NULL, 1, out, off);
}
int loan_lock(Table *t, off_t off, int lid, LoanRecord *out) {
    return kind_lock(t, K_LOAN, 0, off, lid, out);
}
int loan_stage(RecWrite *w, Table *t, off_t off, const LoanRecord *l) {
    char line[REC_BUF_MAX];
    format_loan_line(line, sizeof(line), l);
    return rec_set(w, t, off, line);
}

int loan_create(LoanRecord *l) {
    Table t;
    if (tbl_open(&t, TBL_LOANS) != 0) return -1;
    if (tbl_lock_append(&t) != 0) { tbl_close(&t); return -1; }
    int nid = tbl_next_id(&t);
    off_t end = tbl_end(&t);
    RecWrite w;
    l->loan_id = nid;
    int rc = (nid > 0 && end >= 0 && loan_stage(&w, &t, end, l) == 0 && rec_commit(&w, 1) == 0) ? 0 : -1;
    tbl_unlock_append(&t);
    tbl_close(&t);
    return rc;
}

int fb_find(Table *t, int id, FeedbackRecord *out, off_t *off) {
    return kind_find(t, K_FEEDBACK, 0, id, NULL, 1, out, off);
}
int fb_lock(Table *t, off_t off, int id, FeedbackRecord *out) {
    return kind_lock(t, K_FEEDBACK, 0, off, id, out);
}
int fb_stage(RecWrite *w, Table *t, off_t off, const FeedbackRecord *f) {
    char line[REC_BUF_MAX];
    format_feedback_line(line, sizeof(line), f);
    return rec_set(w, t, off, line);
}

int fb_create(FeedbackRecord *f) {
    Table t;
    if (tbl_open(&t, TBL_FEEDBACK) != 0) return -1;
    if (tbl_lock_append(&t) != 0) { tbl_close(&t); return -1; }
    int nid = tbl_next_id(&t);
    off_t end = tbl_end(&t);
    RecWrite w;
    f->id = nid;
    int rc = (nid > 0 && end >= 0 && fb_stage(&w, &t, end, f) == 0 && rec_commit(&w, 1) == 0) ? 0 : -1;
    tbl_unlock_append(&t);
    tbl_close(&t);
    return rc;
}

/* Iterate every record of a table: loads a lock-free snapshot, skips the
 * header. Use with row_next(). */
int rows_begin(Table *t, LineReader *lr) {
    char hdr[REC_BUF_MAX];
    if (tbl_load(t, lr) != 0) return -1;
    lr_next(lr, hdr, sizeof(hdr));
    return 0;
}

/* Next row. For fixed-width tables the row is re-read under a SHARED record lock
 * (waits only if somebody is changing that very row), so a listing never shows a
 * half-written record. Passbook rows are append-only and need no re-read. */
int row_next(Table *t, LineReader *lr, char *line, size_t size) {
    size_t rl = t->def->rec_len;
    while (lr_next(lr, line, size)) {
        if (rl > 0 && lr->pos >= rl) {
            off_t off = (off_t)(lr->pos - rl);
            if (tbl_lock_rec(t, off, 0) == 0) {
                int rc = tbl_read_rec(t, off, line, size);
                tbl_unlock_rec(t, off);
                if (rc != 1) continue;
            }
        }
        trim_string(line);
        if (line[0]) return 1;
    }
    return 0;
}

/* Read one account row under a shared record lock. 1 ok, 0 gone. */
int acct_read(Table *t, int role, off_t off, int id, AccountRecord *out) {
    if (tbl_lock_rec(t, off, 0) != 0) return -1;
    char line[REC_BUF_MAX];
    int rc = tbl_read_rec(t, off, line, sizeof(line));
    tbl_unlock_rec(t, off);
    if (rc != 1) return rc < 0 ? -1 : 0;
    return (parse_account_line(role, line, out) && out->id == id) ? 1 : 0;
}
