#include "employee.h"
#include "auth.h"
#include "common.h"
#include "records.h"
#include "utils.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void add_customer(int sock) {
    char buf[BUFFER_SIZE];
    char username[FIELD_MAX], password[FIELD_MAX];
    double balance;

    send_message(sock, "Enter username: ");
    if (!read_input(sock, buf, BUFFER_SIZE)) return;
    if (!is_valid_field(buf)) {
        send_message(sock, "Invalid username (1-49 characters, no commas)\n");
        return;
    }
    safe_copy(username, buf, sizeof(username));

    send_message(sock, "Enter password: ");
    if (!read_input(sock, buf, BUFFER_SIZE)) return;
    if (!is_valid_field(buf)) {
        send_message(sock, "Invalid password (1-49 characters, no commas)\n");
        return;
    }
    safe_copy(password, buf, sizeof(password));

    send_message(sock, "Initial balance: ");
    if (!read_input(sock, buf, BUFFER_SIZE)) return;
    if (!parse_amount(buf, &balance, 1)) {
        send_message(sock, "Invalid balance\n");
        return;
    }

    /* Append lock: duplicate-username check + new id + write are ONE step; no
     * existing customer row is locked, so everyone else keeps working. */
    AccountRecord r = { .balance = balance, .active = ACCOUNT_ACTIVE };
    safe_copy(r.username, username, sizeof(r.username));
    safe_copy(r.password, password, sizeof(r.password));
    int cr = acct_create(ROLE_CUSTOMER, &r);
    int new_id = r.id;
    const char *err = NULL;
    if (cr == 0)      err = "Username already exists\n";
    else if (cr < 0)  err = "Error saving customer\n";

    if (err) { send_message(sock, err); return; }
    if (balance > 0) log_transaction(new_id, "OPENING_DEPOSIT", balance, balance);

    snprintf(buf, sizeof(buf), "Customer created! ID: %d\n", new_id);
    send_message(sock, buf);
}

static void view_assigned_loans(int sock, int eid) {
    char emp_id_str[20];
    snprintf(emp_id_str, sizeof(emp_id_str), "%d", eid);

    StrBuf out;
    sb_init(&out);
    int count = 0;
    sb_appendf(&out, "\n=== Assigned Loans ===\n");

    Table t;
    if (tbl_open(&t, TBL_LOANS) == 0) {
        LineReader lr;
        if (rows_begin(&t, &lr) == 0) {
            char line[REC_BUF_MAX];
            while (row_next(&t, &lr, line, sizeof(line))) {
                LoanRecord l;
                if (parse_loan_line(line, &l) && strcmp(l.assigned, emp_id_str) == 0) {
                    sb_appendf(&out, "Loan ID: %d | Customer: %d | Amount: %.2f | Type: %s | "
                                     "Tenure: %dy | Status: %s\n",
                               l.loan_id, l.customer_id, l.amount, l.type, l.tenure, l.status);
                    count++;
                }
            }
            lr_close(&lr);
        }
        tbl_close(&t);
    }

    if (count == 0) sb_appendf(&out, "No loans assigned to you\n");
    if (out.data) send_message(sock, out.data);
    sb_free(&out);
}

/* Record-level version of loan processing.
 *  - Locks ONE loan row (not the loans file) and, for an approval, ONE customer row.
 *  - Lock order: LOANS < CUSTOMERS (table order), inside a table by offset.
 *  - Approval changes the loan row AND the customer's balance in a single
 *    journal entry: after a crash both happen or neither (v3 could leave
 *    "approved but not credited").                                            */
static void process_loan(int sock, int eid) {
    char buf[BUFFER_SIZE];
    int lid, approve;

    send_message(sock, "Enter loan ID: ");
    if (!read_input(sock, buf, BUFFER_SIZE)) return;
    if (!parse_int(buf, &lid) || lid <= 0) { send_message(sock, "Invalid loan ID\n"); return; }

    send_message(sock, "Approve (1) or Reject (0): ");
    if (!read_input(sock, buf, BUFFER_SIZE)) return;
    if (!parse_int(buf, &approve) || (approve != 0 && approve != 1)) {
        send_message(sock, "Please enter 1 or 0\n");
        return;
    }

    char emp_id_str[20];
    snprintf(emp_id_str, sizeof(emp_id_str), "%d", eid);

    enum { NOT_FOUND, NOT_YOURS, NOT_PENDING, DONE, CREDIT_FAIL, IO_FAIL } status = NOT_FOUND;
    LoanRecord l;
    memset(&l, 0, sizeof(l));
    double new_balance = 0;

    Table lt;
    if (tbl_open(&lt, TBL_LOANS) != 0) {
        send_message(sock, "Error opening loans file\n");
        return;
    }

    off_t l_off;
    int lf = loan_find(&lt, lid, &l, &l_off);              /* look up first, no record lock held */
    if (lf < 0) status = IO_FAIL;
    if (lf == 1) {
        int lk = loan_lock(&lt, l_off, lid, &l);           /* lock this loan row + re-read */
        if (lk < 0) status = IO_FAIL;
        if (lk == 1) {
            if (strcmp(l.assigned, emp_id_str) != 0)       status = NOT_YOURS;
            else if (strcmp(l.status, "pending") != 0)     status = NOT_PENDING;
            else if (!approve) {
                RecWrite w;
                safe_copy(l.status, "rejected", sizeof(l.status));
                status = (loan_stage(&w, &lt, l_off, &l) == 0 && rec_commit(&w, 1) == 0) ? DONE : IO_FAIL;
            } else {
                Table ct;
                if (tbl_open(&ct, TBL_CUSTOMERS) != 0) {
                    status = IO_FAIL;
                } else {
                    AccountRecord cust;
                    off_t c_off;
                    int cf = acct_find(&ct, ROLE_CUSTOMER, l.customer_id, &cust, &c_off);
                    if (cf < 0) status = IO_FAIL;
                    else if (cf == 0) status = CREDIT_FAIL;
                    else {
                        int ck = acct_lock(&ct, ROLE_CUSTOMER, c_off, l.customer_id, &cust);
                        if (ck < 0) status = IO_FAIL;
                        else if (ck == 0 || cust.active != ACCOUNT_ACTIVE) {
                            if (ck == 1) tbl_unlock_rec(&ct, c_off);
                            status = CREDIT_FAIL;           /* loan stays pending */
                        } else {
                            RecWrite w[2];
                            safe_copy(l.status, "approved", sizeof(l.status));
                            cust.balance += l.amount;
                            if (loan_stage(&w[0], &lt, l_off, &l) == 0 &&
                                acct_stage(&w[1], &ct, ROLE_CUSTOMER, c_off, &cust) == 0 &&
                                rec_commit(w, 2) == 0) {
                                new_balance = cust.balance;
                                status = DONE;
                                log_transaction(l.customer_id, "LOAN_CREDIT", l.amount, new_balance);
                            } else {
                                status = IO_FAIL;
                            }
                            tbl_unlock_rec(&ct, c_off);
                        }
                    }
                    tbl_close(&ct);
                }
            }
            tbl_unlock_rec(&lt, l_off);
        }
    }
    tbl_close(&lt);

    switch (status) {
        case DONE:
            if (approve) {
                snprintf(buf, sizeof(buf),
                         "Loan approved! Amount %.2f credited to customer %d's account\n",
                         l.amount, l.customer_id);
                send_message(sock, buf);
            } else {
                send_message(sock, "Loan rejected\n");
            }
            break;
        case NOT_YOURS:   send_message(sock, "This loan is not assigned to you\n"); break;
        case NOT_PENDING: send_message(sock, "This loan has already been processed\n"); break;
        case CREDIT_FAIL: send_message(sock, "Customer account is missing, deactivated or closed; loan left pending\n"); break;
        case IO_FAIL:     send_message(sock, "Error saving loan file\n"); break;
        default:          send_message(sock, "Loan not found\n"); break;
    }
}

static void view_customer_transactions(int sock) {
    char buf[BUFFER_SIZE];
    int cid;

    send_message(sock, "Enter customer ID: ");
    if (!read_input(sock, buf, BUFFER_SIZE)) return;
    if (!parse_int(buf, &cid) || cid <= 0) { send_message(sock, "Invalid ID\n"); return; }

    StrBuf out;
    sb_init(&out);
    int count = 0;
    sb_appendf(&out, "\n=== Customer Transaction History (Passbook) ===\n");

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

    if (count == 0) sb_appendf(&out, "No transactions found for this customer\n");
    if (out.data) send_message(sock, out.data);
    sb_free(&out);
}

/* Closes a customer account (PDF: employee "opening, modifying, or closing
 * accounts"). The row is NOT deleted: it is marked ACCOUNT_CLOSED, so the
 * customer id can never be reused and the passbook history stays valid.
 * Rule: the balance must be 0.00 (money never disappears). */
static void close_account(int sock) {
    char buf[BUFFER_SIZE];
    int cid;

    send_message(sock, "Enter customer ID to close: ");
    if (!read_input(sock, buf, BUFFER_SIZE)) return;
    if (!parse_int(buf, &cid) || cid <= 0) { send_message(sock, "Invalid ID\n"); return; }

    send_message(sock, "Type YES to permanently close this account: ");
    if (!read_input(sock, buf, BUFFER_SIZE)) return;
    if (strcmp(buf, "YES") != 0) { send_message(sock, "Cancelled\n"); return; }

    enum { C_NOT_FOUND, C_ALREADY, C_HAS_BALANCE, C_DONE, C_IO } status = C_NOT_FOUND;

    Table t;
    if (tbl_open(&t, TBL_CUSTOMERS) != 0) {
        send_message(sock, "Error opening file\n");
        return;
    }
    AccountRecord r;
    off_t off;
    int f = acct_find(&t, ROLE_CUSTOMER, cid, &r, &off);
    if (f < 0) status = C_IO;
    if (f == 1) {
        int lk = acct_lock(&t, ROLE_CUSTOMER, off, cid, &r);   /* lock only this customer's row */
        if (lk < 0) status = C_IO;
        if (lk == 1) {
            if (r.active == ACCOUNT_CLOSED)  status = C_ALREADY;
            else if (r.balance > 0.004)      status = C_HAS_BALANCE;
            else {
                RecWrite w;
                r.active = ACCOUNT_CLOSED;
                if (acct_stage(&w, &t, ROLE_CUSTOMER, off, &r) == 0 && rec_commit(&w, 1) == 0) {
                    status = C_DONE;
                    log_transaction(cid, "ACCOUNT_CLOSED", 0.0, 0.0);
                } else {
                    status = C_IO;
                }
            }
            tbl_unlock_rec(&t, off);
        }
    }
    tbl_close(&t);

    switch (status) {
        case C_DONE:        send_message(sock, "Account closed\n"); break;
        case C_ALREADY:     send_message(sock, "Account is already closed\n"); break;
        case C_HAS_BALANCE: send_message(sock, "Balance must be 0.00 before closing (customer must withdraw or transfer it first)\n"); break;
        case C_IO:          send_message(sock, "Error saving changes\n"); break;
        default:            send_message(sock, "Account not found\n"); break;
    }
}

void handle_employee(int sock, int eid) {
    char buffer[BUFFER_SIZE];

    for (;;) {
        send_message(sock,
            "\n=== Employee Menu ===\n"
            "1. Add New Customer\n"
            "2. Modify Customer Details\n"
            "3. Process Loan Applications\n"
            "4. View Assigned Loan Applications\n"
            "5. View Customer Transactions (Passbook)\n"
            "6. Change Password\n"
            "7. Close Customer Account\n"
            "8. Logout\n"
            "Choice: ");

        if (!read_input(sock, buffer, BUFFER_SIZE)) return;
        int choice;
        if (!parse_int(buffer, &choice)) choice = -1;

        switch (choice) {
            case 1: add_customer(sock); break;
            case 2: modify_account_details(sock, ROLE_CUSTOMER); break;
            case 3: process_loan(sock, eid); break;
            case 4: view_assigned_loans(sock, eid); break;
            case 5: view_customer_transactions(sock); break;
            case 6: change_password(sock, ROLE_EMPLOYEE, eid); break;
            case 7: close_account(sock); break;
            case 8: return;
            default: send_message(sock, "Invalid choice\n");
        }
    }
}
