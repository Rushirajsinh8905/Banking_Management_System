#ifndef RECORDS_H
#define RECORDS_H

/* ---------------------------------------------------------------------------
 * One place that knows the CSV layout of every data file.
 * Before this, the same sscanf()/fprintf() format strings were copy-pasted
 * in ~15 functions across customer.c, employee.c, manager.c and admin.c.
 * ------------------------------------------------------------------------- */

#include "common.h"
#include "utils.h"
#include "storage.h"
#include <stddef.h>

#define CUSTOMERS_CSV     DATA_DIR "/customers.csv"
#define EMPLOYEES_CSV     DATA_DIR "/employees.csv"
#define MANAGERS_CSV      DATA_DIR "/managers.csv"
#define ADMINS_CSV        DATA_DIR "/admins.csv"
#define LOANS_CSV         DATA_DIR "/loans.csv"
#define FEEDBACK_CSV      DATA_DIR "/feedback.csv"
#define TRANSACTIONS_CSV  DATA_DIR "/transactions.csv"


/* Account row: customers have balance/active, staff rows only id/user/pass */
typedef struct {
    int    id;
    char   username[FIELD_MAX];
    char   password[FIELD_MAX];
    double balance;
    int    active;
} AccountRecord;

typedef struct {
    int    loan_id;
    int    customer_id;
    double amount;
    char   type[20];
    int    tenure;
    char   status[20];       /* pending / approved / rejected            */
    char   assigned[20];     /* employee id as text, or "unassigned"      */
} LoanRecord;

typedef struct {
    int  id;
    int  customer_id;
    char message[256];
    int  reviewed;
} FeedbackRecord;

int         role_is_valid(int role);
const char *role_name(int role);
TableId     role_tbl(int role);
const char *role_csv_path(int role);

int  parse_account_line(int role, const char *line, AccountRecord *r);
void format_account_line(int role, char *buf, size_t size, const AccountRecord *r);  /* ends with '\n' */

/* ---- Record-level access (v4). Lock rules: see storage.h ----------------
 * find: shared scan lock inside; returns 1 found / 0 not found / -1 error and the
 *       record's byte offset (use it for the next step).
 * lock: exclusive byte-range lock on that record + re-read; 1 = locked and still
 *       the same id, 0 = vanished (lock already released), -1 = error.
 * stage: format the new content into a RecWrite; rec_commit() writes it.      */
int  acct_find(Table *t, int role, int id, AccountRecord *out, off_t *off);
int  acct_find_ap(Table *t, int role, int id, AccountRecord *out, off_t *off);   /* caller holds the append lock */
int  acct_find_name(Table *t, int role, const char *username, AccountRecord *out, off_t *off);
int  acct_lock(Table *t, int role, off_t off, int id, AccountRecord *out);
int  acct_stage(RecWrite *w, Table *t, int role, off_t off, const AccountRecord *r);
int  acct_peek_id(int role, int id, AccountRecord *out);          /* open+find+close */
int  acct_peek_name(int role, const char *username, AccountRecord *out);
int  acct_create(int role, AccountRecord *r);       /* 1 created (r->id set), 0 username taken, -1 error */
int  acct_rename_check(Table *t, int role, const char *username, int self_id); /* 1 = taken; call holding the append lock */
int  rec_stage_tombstone(RecWrite *w, Table *t, off_t off, int id);

int  loan_find(Table *t, int lid, LoanRecord *out, off_t *off);
int  loan_lock(Table *t, off_t off, int lid, LoanRecord *out);
int  loan_stage(RecWrite *w, Table *t, off_t off, const LoanRecord *l);
int  loan_create(LoanRecord *l);                     /* assigns l->loan_id; 0 ok */
int  fb_find(Table *t, int id, FeedbackRecord *out, off_t *off);
int  fb_lock(Table *t, off_t off, int id, FeedbackRecord *out);
int  fb_stage(RecWrite *w, Table *t, off_t off, const FeedbackRecord *f);
int  fb_create(FeedbackRecord *f);                   /* assigns f->id; 0 ok */

/* Listing: rows_begin loads the table (shared scan lock), row_next walks it. */
int  rows_begin(Table *t, LineReader *lr);
int  row_next(Table *t, LineReader *lr, char *line, size_t size);
int  acct_read(Table *t, int role, off_t off, int id, AccountRecord *out);   /* shared record lock */

/* Build one CSV line (with trailing '\n') into buf. Used with append_line(). */
void format_loan_line(char *buf, size_t size, const LoanRecord *l);
void format_feedback_line(char *buf, size_t size, const FeedbackRecord *f);

int  parse_loan_line(const char *line, LoanRecord *l);

int  parse_feedback_line(const char *line, FeedbackRecord *f);

#endif
