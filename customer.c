#include "customer.h"
#include "auth.h"
#include "common.h"
#include "records.h"
#include "utils.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* Rule followed everywhere below: take the lock, touch the file, release the
 * lock, THEN talk to the client. Never block on the network with a lock held. */

static void view_balance(int sock, int cid) {
    AccountRecord r;
    char msg[100];

    int found = 0;
    Table t;
    if (tbl_open(&t, TBL_CUSTOMERS) == 0) {
        off_t off;
        if (acct_find(&t, ROLE_CUSTOMER, cid, &r, &off) == 1)
            found = acct_read(&t, ROLE_CUSTOMER, off, cid, &r);   /* shared lock on this row only */
        tbl_close(&t);
    }

    if (found == 1) snprintf(msg, sizeof(msg), "Balance: %.2f\n", r.balance);
    else            snprintf(msg, sizeof(msg), "Error: account not found\n");
    send_message(sock, msg);
}

/* status codes for balance operations */
enum { OP_NOT_FOUND = 0, OP_OK, OP_INSUFFICIENT, OP_INACTIVE, OP_IO_ERROR,
       OP_NO_RECIPIENT, OP_RECIPIENT_INACTIVE };

static void update_balance(int sock, int cid, double amount, int is_deposit) {
    int status = OP_NOT_FOUND;
    double new_balance = 0;

    /* Record lock: only THIS customer's row is locked. Deposits/withdrawals of
     * other customers run in parallel. */
    Table t;
    if (tbl_open(&t, TBL_CUSTOMERS) != 0) {
        send_message(sock, "Error opening file\n");
        return;
    }
    AccountRecord r;
    off_t off;
    if (acct_find(&t, ROLE_CUSTOMER, cid, &r, &off) == 1) {      /* 1. look up (no record lock held) */
        int lk = acct_lock(&t, ROLE_CUSTOMER, off, cid, &r);     /* 2. lock + re-read the row */
        if (lk == 1) {
            if (r.active != ACCOUNT_ACTIVE) {
                status = OP_INACTIVE;
            } else if (!is_deposit && r.balance < amount) {
                status = OP_INSUFFICIENT;
            } else {
                RecWrite w;
                r.balance += is_deposit ? amount : -amount;
                if (acct_stage(&w, &t, ROLE_CUSTOMER, off, &r) == 0 && rec_commit(&w, 1) == 0) {
                    new_balance = r.balance;
                    status = OP_OK;
                    log_transaction(cid, is_deposit ? "DEPOSIT" : "WITHDRAWAL", amount, new_balance);
                } else {
                    status = OP_IO_ERROR;
                }
            }
            tbl_unlock_rec(&t, off);                              /* 3. release */
        } else if (lk < 0) {
            status = OP_IO_ERROR;
        }
    }
    tbl_close(&t);

    char msg[BUFFER_SIZE];
    switch (status) {
        case OP_OK:
            snprintf(msg, sizeof(msg), "Success! New balance: %.2f\n", new_balance); break;
        case OP_INSUFFICIENT: safe_copy(msg, "Insufficient balance\n", sizeof(msg)); break;
        case OP_INACTIVE:     safe_copy(msg, "Account is deactivated or closed\n", sizeof(msg)); break;
        case OP_IO_ERROR:     safe_copy(msg, "Error saving changes\n", sizeof(msg)); break;
        default:              safe_copy(msg, "Error: account not found\n", sizeof(msg)); break;
    }
    send_message(sock, msg);
}

static void transfer_funds(int sock, int cid) {
    char buf[BUFFER_SIZE];
    int recipient_id;
    double amount;

    send_message(sock, "Enter recipient ID: ");
    if (!read_input(sock, buf, BUFFER_SIZE)) return;
    if (!parse_int(buf, &recipient_id) || recipient_id <= 0) {
        send_message(sock, "Invalid recipient ID\n");
        return;
    }

    send_message(sock, "Enter amount: ");
    if (!read_input(sock, buf, BUFFER_SIZE)) return;
    if (!parse_amount(buf, &amount, 0) || recipient_id == cid) {
        send_message(sock, "Invalid transfer\n");
        return;
    }

    int status = OP_OK;
    double sender_balance = 0, recipient_balance = 0;

    Table t;
    if (tbl_open(&t, TBL_CUSTOMERS) != 0) {
        send_message(sock, "Error opening file\n");
        return;
    }

    AccountRecord s_rec, r_rec;
    off_t s_off = 0, r_off = 0;
    int s_locked = 0, r_locked = 0;

    /* 1. look both rows up first (no record lock held while scanning) */
    int sf = acct_find(&t, ROLE_CUSTOMER, cid, &s_rec, &s_off);
    int rf = (sf == 1) ? acct_find(&t, ROLE_CUSTOMER, recipient_id, &r_rec, &r_off) : 0;
    if (sf < 0 || rf < 0) status = OP_IO_ERROR;
    else if (sf == 0) status = OP_NOT_FOUND;
    else if (rf == 0) status = OP_NO_RECIPIENT;

    /* 2. lock the two records in ASCENDING OFFSET order: two opposite transfers
     *    (A->B and B->A) therefore take the locks in the same order: no deadlock. */
    if (status == OP_OK) {
        int s_first = (s_off < r_off);
        off_t first = s_first ? s_off : r_off, second = s_first ? r_off : s_off;
        int first_id = s_first ? cid : recipient_id, second_id = s_first ? recipient_id : cid;
        AccountRecord *first_rec = s_first ? &s_rec : &r_rec, *second_rec = s_first ? &r_rec : &s_rec;
        int *first_flag = s_first ? &s_locked : &r_locked, *second_flag = s_first ? &r_locked : &s_locked;

        int a = acct_lock(&t, ROLE_CUSTOMER, first, first_id, first_rec);
        if (a == 1) *first_flag = 1;
        int b = (a == 1) ? acct_lock(&t, ROLE_CUSTOMER, second, second_id, second_rec) : a;
        if (b == 1) *second_flag = 1;
        if (a < 0 || b < 0) status = OP_IO_ERROR;
        else if (a == 0 || b == 0) status = (a == 0 ? (s_first ? OP_NOT_FOUND : OP_NO_RECIPIENT)
                                                    : (s_first ? OP_NO_RECIPIENT : OP_NOT_FOUND));
    }

    /* 3. check + change both rows (all-or-nothing through the journal) */
    if (status == OP_OK) {
        if (s_rec.active != ACCOUNT_ACTIVE)      status = OP_INACTIVE;
        else if (s_rec.balance < amount)         status = OP_INSUFFICIENT;
        else if (r_rec.active != ACCOUNT_ACTIVE) status = OP_RECIPIENT_INACTIVE;
    }
    if (status == OP_OK) {
        RecWrite w[2];
        s_rec.balance -= amount;
        r_rec.balance += amount;
        if (acct_stage(&w[0], &t, ROLE_CUSTOMER, s_off, &s_rec) != 0 ||
            acct_stage(&w[1], &t, ROLE_CUSTOMER, r_off, &r_rec) != 0 ||
            rec_commit(w, 2) != 0) {
            status = OP_IO_ERROR;
        } else {
            sender_balance = s_rec.balance;
            recipient_balance = r_rec.balance;
            log_transaction(cid, "TRANSFER_OUT", amount, sender_balance);
            log_transaction(recipient_id, "TRANSFER_IN", amount, recipient_balance);
        }
    }

    if (s_locked) tbl_unlock_rec(&t, s_off);
    if (r_locked) tbl_unlock_rec(&t, r_off);
    tbl_close(&t);
    (void)recipient_balance;

    switch (status) {
        case OP_OK:
            snprintf(buf, sizeof(buf), "Transfer successful! Balance: %.2f\n", sender_balance);
            send_message(sock, buf);
            break;
        case OP_INSUFFICIENT:       send_message(sock, "Insufficient balance\n"); break;
        case OP_INACTIVE:           send_message(sock, "Your account is deactivated or closed\n"); break;
        case OP_RECIPIENT_INACTIVE: send_message(sock, "Recipient account is deactivated or closed\n"); break;
        case OP_NO_RECIPIENT:       send_message(sock, "Recipient account not found\n"); break;
        case OP_IO_ERROR:           send_message(sock, "Error saving changes\n"); break;
        default:                    send_message(sock, "Invalid accounts\n"); break;
    }
}

/* Accepts Personal/Home/Education (any case) or just P/H/E. */
static int normalize_loan_type(const char *in, char *out, size_t n) {
    static const char *types[] = { "Personal", "Home", "Education" };
    for (size_t i = 0; i < 3; i++) {
        if (strcasecmp(in, types[i]) == 0 ||
            (strlen(in) == 1 && (in[0] | 0x20) == (types[i][0] | 0x20))) {
            safe_copy(out, types[i], n);
            return 1;
        }
    }
    return 0;
}

static void apply_loan(int sock, int cid) {
    char buf[BUFFER_SIZE];
    double amount;
    int tenure;
    char loan_type[20];

    send_message(sock, "=== Welcome to Loan Portal ===\n");

    send_message(sock, "Enter loan amount: ");
    if (!read_input(sock, buf, BUFFER_SIZE)) return;
    if (!parse_amount(buf, &amount, 0)) {
        send_message(sock, "Invalid amount\n");
        return;
    }

    send_message(sock, "Enter loan type (Personal/Home/Education): ");
    if (!read_input(sock, buf, BUFFER_SIZE)) return;
    if (!normalize_loan_type(buf, loan_type, sizeof(loan_type))) {
        send_message(sock, "Invalid loan type\n");
        return;
    }

    send_message(sock, "Enter tenure (years, 1-30): ");
    if (!read_input(sock, buf, BUFFER_SIZE)) return;
    if (!parse_int(buf, &tenure) || tenure <= 0 || tenure > 30) {
        send_message(sock, "Invalid tenure\n");
        return;
    }

    /* id generation + append happen under the table's APPEND lock (one byte), so two
     * customers applying at the same moment can never get the same loan id, while
     * other loans can still be read or approved. */
    LoanRecord l = { .customer_id = cid, .amount = amount, .tenure = tenure };
    safe_copy(l.type, loan_type, sizeof(l.type));
    safe_copy(l.status, "pending", sizeof(l.status));
    safe_copy(l.assigned, "unassigned", sizeof(l.assigned));
    int loan_id = (loan_create(&l) == 0) ? l.loan_id : -1;

    if (loan_id < 0) {
        send_message(sock, "Error submitting loan\n");
        return;
    }
    snprintf(buf, sizeof(buf), "Loan application successful! Loan ID: %d\n", loan_id);
    send_message(sock, buf);
}

static void check_loan_status(int sock, int cid) {
    StrBuf out;
    sb_init(&out);
    int count = 0;

    sb_appendf(&out, "\n=== Your Loan Applications ===\n"
                     "Loan ID | Amount       | Type       | Tenure | Status    | Assigned To\n"
                     "---------------------------------------------------------------------\n");

    Table t;
    if (tbl_open(&t, TBL_LOANS) == 0) {
        LineReader lr;
        if (rows_begin(&t, &lr) == 0) {                  /* lock-free snapshot */
            char line[REC_BUF_MAX];
            while (row_next(&t, &lr, line, sizeof(line))) {
                LoanRecord l;
                if (parse_loan_line(line, &l) && l.customer_id == cid) {
                    sb_appendf(&out, "%7d | %12.2f | %-10s | %6d | %-9s | %-12s\n",
                               l.loan_id, l.amount, l.type, l.tenure, l.status, l.assigned);
                    count++;
                }
            }
            lr_close(&lr);
        }
        tbl_close(&t);
    }

    if (count == 0) sb_appendf(&out, "No loan applications found\n");
    if (out.data) send_message(sock, out.data);
    sb_free(&out);
}

static void add_feedback(int sock, int cid) {
    char buf[BUFFER_SIZE];

    send_message(sock, "Enter feedback message: ");
    if (!read_input(sock, buf, BUFFER_SIZE)) return;
    if (buf[0] == '\0') {
        send_message(sock, "Feedback cannot be empty\n");
        return;
    }

    FeedbackRecord f;
    memset(&f, 0, sizeof(f));
    f.customer_id = cid;
    safe_copy(f.message, buf, sizeof(f.message));   /* commas sanitised on write */

    int fb_ok = (fb_create(&f) == 0);   /* append lock: next id + write */

    send_message(sock, fb_ok ? "Feedback submitted successfully\n" : "Error saving feedback\n");
}

static void view_transactions(int sock, int cid) {
    StrBuf out;
    sb_init(&out);
    int count = 0;

    sb_appendf(&out, "\n=== Transaction History ===\n");

    Table t;
    if (tbl_open(&t, TBL_TRANSACTIONS) == 0) {
        LineReader lr;
        if (tbl_load(&t, &lr) == 0) {
            char line[256];
            lr_next(&lr, line, sizeof(line));            /* header */
            while (lr_next(&lr, line, sizeof(line))) {
                int customer_id;
                char type[20], timestamp[50];
                double amount, balance_after;
                trim_string(line);
                if (sscanf(line, "%d,%19[^,],%lf,%lf,%49[^\n]",
                           &customer_id, type, &amount, &balance_after, timestamp) == 5 &&
                    customer_id == cid) {
                    sb_appendf(&out, "%s: %.2f | Balance: %.2f | %s\n",
                               type, amount, balance_after, timestamp);
                    count++;
                }
            }
            lr_close(&lr);
        }
        tbl_close(&t);
    }

    if (count == 0) sb_appendf(&out, "No transactions found\n");
    if (out.data) send_message(sock, out.data);
    sb_free(&out);
}

void handle_customer(int sock, int cid) {
    char buffer[BUFFER_SIZE];

    for (;;) {
        send_message(sock,
            "\n=== Customer Menu ===\n"
            "1. View Account Balance\n"
            "2. Deposit Money\n"
            "3. Withdraw Money\n"
            "4. Transfer Funds\n"
            "5. Apply for a Loan\n"
            "6. Check Loan Status\n"
            "7. Change Password\n"
            "8. Add Feedback\n"
            "9. View Transaction History\n"
            "10. Logout\n"
            "Choice: ");

        if (!read_input(sock, buffer, BUFFER_SIZE)) return;   /* disconnect */
        int choice;
        if (!parse_int(buffer, &choice)) choice = -1;

        double amount;
        switch (choice) {
            case 1: view_balance(sock, cid); break;
            case 2:
            case 3:
                send_message(sock, "Enter amount: ");
                if (!read_input(sock, buffer, BUFFER_SIZE)) return;
                /* FIX: negative / zero / non-numeric amounts used to be
                 * accepted -> "deposit -500" was a withdrawal that skipped
                 * the balance check. */
                if (!parse_amount(buffer, &amount, 0)) {
                    send_message(sock, "Invalid amount (must be a positive number)\n");
                    break;
                }
                update_balance(sock, cid, amount, choice == 2);
                break;
            case 4: transfer_funds(sock, cid); break;
            case 5: apply_loan(sock, cid); break;
            case 6: check_loan_status(sock, cid); break;
            case 7: change_password(sock, ROLE_CUSTOMER, cid); break;
            case 8: add_feedback(sock, cid); break;
            case 9: view_transactions(sock, cid); break;
            case 10: return;
            default: send_message(sock, "Invalid choice\n");
        }
    }
}
