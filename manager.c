#include "manager.h"
#include "auth.h"
#include "common.h"
#include "records.h"
#include "utils.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void activate_account(int sock) {
    char buf[BUFFER_SIZE];
    int cid, activate;

    send_message(sock, "Enter customer ID: ");
    if (!read_input(sock, buf, BUFFER_SIZE)) return;
    if (!parse_int(buf, &cid) || cid <= 0) { send_message(sock, "Invalid ID\n"); return; }

    send_message(sock, "Activate (1) or Deactivate (0): ");
    if (!read_input(sock, buf, BUFFER_SIZE)) return;
    if (!parse_int(buf, &activate) || (activate != 0 && activate != 1)) {
        send_message(sock, "Please enter 1 or 0\n");
        return;
    }

    int found = 0, closed = 0, ok = 1;

    Table t;
    if (tbl_open(&t, TBL_CUSTOMERS) != 0) {
        send_message(sock, "Error opening file\n");
        return;
    }
    AccountRecord r;
    off_t off;
    int f = acct_find(&t, ROLE_CUSTOMER, cid, &r, &off);
    if (f < 0) ok = 0;
    if (f == 1) {
        int lk = acct_lock(&t, ROLE_CUSTOMER, off, cid, &r);     /* only this customer's row */
        if (lk < 0) ok = 0;
        if (lk == 1) {
            if (r.active == ACCOUNT_CLOSED) {
                closed = 1;                 /* closed accounts stay closed */
            } else {
                RecWrite w;
                r.active = activate ? ACCOUNT_ACTIVE : ACCOUNT_DEACTIVATED;
                ok = (acct_stage(&w, &t, ROLE_CUSTOMER, off, &r) == 0 && rec_commit(&w, 1) == 0);
                found = 1;
            }
            tbl_unlock_rec(&t, off);
        }
    }
    tbl_close(&t);

    if (!ok)        send_message(sock, "Error saving changes\n");
    else if (closed) send_message(sock, "Account is closed and cannot be changed\n");
    else if (found) send_message(sock, activate ? "Account activated\n" : "Account deactivated\n");
    else            send_message(sock, "Account not found\n");
}

static void assign_loan(int sock) {
    char buf[BUFFER_SIZE];
    int lid, eid;

    send_message(sock, "Enter loan ID: ");
    if (!read_input(sock, buf, BUFFER_SIZE)) return;
    if (!parse_int(buf, &lid) || lid <= 0) { send_message(sock, "Invalid loan ID\n"); return; }

    send_message(sock, "Enter employee ID: ");
    if (!read_input(sock, buf, BUFFER_SIZE)) return;
    if (!parse_int(buf, &eid) || eid <= 0) { send_message(sock, "Invalid employee ID\n"); return; }

    /* FIX: loans could be assigned to employee IDs that don't exist. */
    int emp_exists = acct_peek_id(ROLE_EMPLOYEE, eid, NULL);
    if (emp_exists != 1) {
        send_message(sock, "Employee not found\n");
        return;
    }

    enum { NOT_FOUND, NOT_PENDING, DONE, IO_FAIL } status = NOT_FOUND;

    Table t;
    if (tbl_open(&t, TBL_LOANS) != 0) {
        send_message(sock, "Error opening file\n");
        return;
    }
    LoanRecord l;
    off_t off;
    int f = loan_find(&t, lid, &l, &off);
    if (f < 0) status = IO_FAIL;
    if (f == 1) {
        int lk = loan_lock(&t, off, lid, &l);               /* lock only this loan row */
        if (lk < 0) status = IO_FAIL;
        if (lk == 1) {
            if (strcmp(l.status, "pending") != 0) {
                status = NOT_PENDING;
            } else {
                RecWrite w;
                snprintf(l.assigned, sizeof(l.assigned), "%d", eid);
                status = (loan_stage(&w, &t, off, &l) == 0 && rec_commit(&w, 1) == 0) ? DONE : IO_FAIL;
            }
            tbl_unlock_rec(&t, off);
        }
    }
    tbl_close(&t);

    switch (status) {
        case DONE:        send_message(sock, "Loan assigned\n"); break;
        case NOT_PENDING: send_message(sock, "Loan has already been processed\n"); break;
        case IO_FAIL:     send_message(sock, "Error saving changes\n"); break;
        default:          send_message(sock, "Loan not found\n"); break;
    }
}

static void view_feedback(int sock) {
    StrBuf out;
    sb_init(&out);
    int count = 0, unreviewed = 0;
    sb_appendf(&out, "\n=== Customer Feedback ===\n");

    Table t;
    if (tbl_open(&t, TBL_FEEDBACK) == 0) {
        LineReader lr;
        if (rows_begin(&t, &lr) == 0) {
            char line[REC_BUF_MAX];
            while (row_next(&t, &lr, line, sizeof(line))) {
                FeedbackRecord f;
                if (parse_feedback_line(line, &f)) {
                    sb_appendf(&out, "ID: %d | Customer: %d | Message: %s | Reviewed: %s\n",
                               f.id, f.customer_id, f.message, f.reviewed ? "Yes" : "No");
                    count++;
                    if (!f.reviewed) unreviewed++;
                }
            }
            lr_close(&lr);
        }
        tbl_close(&t);
    }

    if (count == 0) sb_appendf(&out, "No feedback available\n");
    if (out.data) send_message(sock, out.data);
    sb_free(&out);

    if (unreviewed == 0) return;

    /* NEW: the 'reviewed' column existed but nothing ever set it. */
    char buf[BUFFER_SIZE];
    send_message(sock, "Mark all feedback as reviewed? (y/n): ");
    if (!read_input(sock, buf, BUFFER_SIZE)) return;
    if (buf[0] != 'y' && buf[0] != 'Y') return;

    /* Mark reviewed row by row: each feedback row is locked only while it is changed,
     * so customers can keep submitting feedback meanwhile. */
    int ok = 0;
    if (tbl_open(&t, TBL_FEEDBACK) == 0) {
        LineReader lr;
        ok = 1;
        if (rows_begin(&t, &lr) == 0) {
            char line[REC_BUF_MAX];
            int ids[4096], n = 0;
            while (n < 4096 && row_next(&t, &lr, line, sizeof(line))) {
                FeedbackRecord f;
                if (parse_feedback_line(line, &f) && !f.reviewed) ids[n++] = f.id;
            }
            lr_close(&lr);
            for (int i = 0; i < n; i++) {
                FeedbackRecord f;
                off_t off;
                if (fb_find(&t, ids[i], &f, &off) != 1) continue;
                int lk = fb_lock(&t, off, ids[i], &f);
                if (lk < 0) { ok = 0; break; }
                if (lk == 1) {
                    RecWrite w;
                    f.reviewed = 1;
                    if (fb_stage(&w, &t, off, &f) != 0 || rec_commit(&w, 1) != 0) ok = 0;
                    tbl_unlock_rec(&t, off);
                    if (!ok) break;
                }
            }
        } else {
            ok = 0;
        }
        tbl_close(&t);
    }

    send_message(sock, ok ? "All feedback marked as reviewed\n" : "Error updating feedback\n");
}

void handle_manager(int sock, int mid) {
    char buffer[BUFFER_SIZE];

    for (;;) {
        send_message(sock,
            "\n=== Manager Menu ===\n"
            "1. Activate/Deactivate Customer Accounts\n"
            "2. Assign Loan Application Processes to Employees\n"
            "3. Review Customer Feedback\n"
            "4. Change Password\n"
            "5. Logout\n"
            "Choice: ");

        if (!read_input(sock, buffer, BUFFER_SIZE)) return;
        int choice;
        if (!parse_int(buffer, &choice)) choice = -1;

        switch (choice) {
            case 1: activate_account(sock); break;
            case 2: assign_loan(sock); break;
            case 3: view_feedback(sock); break;
            case 4: change_password(sock, ROLE_MANAGER, mid); break;
            case 5: return;
            default: send_message(sock, "Invalid choice\n");
        }
    }
}
