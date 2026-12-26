#include "admin.h"
#include "auth.h"
#include "common.h"
#include "records.h"
#include "utils.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void add_employee(int sock) {
    char buf[BUFFER_SIZE];
    char username[FIELD_MAX], password[FIELD_MAX];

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

    AccountRecord r = { .active = 1 };
    safe_copy(r.username, username, sizeof(r.username));
    safe_copy(r.password, password, sizeof(r.password));
    int cr = acct_create(ROLE_EMPLOYEE, &r);      /* append lock: dup check + id + write */
    int new_id = r.id;
    const char *err = NULL;
    if (cr == 0)     err = "Username already exists\n";
    else if (cr < 0) err = "Error saving employee\n";

    if (err) { send_message(sock, err); return; }
    snprintf(buf, sizeof(buf), "Employee created! ID: %d\n", new_id);
    send_message(sock, buf);
}

/* Pending loans assigned to an employee who is being promoted would be stuck
 * forever (the employee ID disappears). Put them back to "unassigned" so a
 * manager can re-assign them. Only the affected loan ROWS are locked, one at a
 * time. Returns number of loans changed, -1 on error. */
static int unassign_pending_loans(int eid) {
    char emp_id_str[20];
    snprintf(emp_id_str, sizeof(emp_id_str), "%d", eid);

    Table t;
    if (tbl_open(&t, TBL_LOANS) != 0) return -1;

    int ids[4096], n = 0, changed = 0, rc = 0;
    LineReader lr;
    if (rows_begin(&t, &lr) != 0) { tbl_close(&t); return -1; }
    char line[REC_BUF_MAX];
    while (n < 4096 && row_next(&t, &lr, line, sizeof(line))) {
        LoanRecord l;
        if (parse_loan_line(line, &l) && strcmp(l.assigned, emp_id_str) == 0 &&
            strcmp(l.status, "pending") == 0) ids[n++] = l.loan_id;
    }
    lr_close(&lr);

    for (int i = 0; i < n && rc == 0; i++) {
        LoanRecord l;
        off_t off;
        if (loan_find(&t, ids[i], &l, &off) != 1) continue;
        int lk = loan_lock(&t, off, ids[i], &l);
        if (lk < 0) { rc = -1; break; }
        if (lk == 0) continue;
        if (strcmp(l.assigned, emp_id_str) == 0 && strcmp(l.status, "pending") == 0) {
            RecWrite w;
            safe_copy(l.assigned, "unassigned", sizeof(l.assigned));
            if (loan_stage(&w, &t, off, &l) == 0 && rec_commit(&w, 1) == 0) changed++;
            else rc = -1;
        }
        tbl_unlock_rec(&t, off);
    }
    tbl_close(&t);
    return rc == 0 ? changed : -1;
}

/* Moves an account from one staff file to the other (promote / demote).
 * Locks: target table APPEND lock first, then the SOURCE record. The removal
 * (tombstone "-<id>" in the source) and the new row in the target are written
 * in ONE journal entry: after a crash the person is in exactly one of the two
 * files. Same order for both directions. */
static void move_staff(int sock, int from_role, int to_role, int id) {
    AccountRecord rec;
    char msg[BUFFER_SIZE];
    int promoting = (from_role == ROLE_EMPLOYEE);
    int new_id = -1, loans_reset = 0;
    const char *err = NULL;

    Table src, dst;
    if (tbl_open(&src, role_tbl(from_role)) != 0) { send_message(sock, "Error opening file\n"); return; }
    if (tbl_open(&dst, role_tbl(to_role)) != 0)   { tbl_close(&src); send_message(sock, "Error opening file\n"); return; }

    off_t s_off;
    int f = acct_find(&src, from_role, id, &rec, &s_off);          /* look up first */
    if (f < 0) err = "Error opening file\n";
    else if (f == 0) err = promoting ? "Employee not found\n" : "Manager not found\n";
    else if (tbl_lock_append(&dst) != 0) err = "Error opening file\n";
    else {
        int taken = acct_rename_check(&dst, to_role, rec.username, -1);
        int lk = (taken == 0) ? acct_lock(&src, from_role, s_off, id, &rec) : -2;
        if (taken < 0) err = "Error opening file\n";
        else if (taken == 1) err = "An account with that username already exists in the target role\n";
        else if (lk == 0) err = promoting ? "Employee not found\n" : "Manager not found\n";
        else if (lk < 0) err = "Error opening file\n";
        else {
            AccountRecord moved = rec;
            int nid = tbl_next_id(&dst);
            off_t end = tbl_end(&dst);
            RecWrite w[2];
            moved.id = nid;
            if (nid < 0 || end < 0 ||
                rec_stage_tombstone(&w[0], &src, s_off, id) != 0 ||
                acct_stage(&w[1], &dst, to_role, end, &moved) != 0 ||
                rec_commit(w, 2) != 0) {
                err = "Error saving changes\n";
            } else {
                new_id = nid;
            }
            tbl_unlock_rec(&src, s_off);
        }
        tbl_unlock_append(&dst);
    }
    tbl_close(&dst);
    tbl_close(&src);

    if (err) { send_message(sock, err); return; }

    if (promoting) loans_reset = unassign_pending_loans(id);   /* after the move, no staff lock held */

    if (promoting) {
        snprintf(msg, sizeof(msg),
                 "Employee promoted to Manager successfully (new Manager ID: %d)\n", new_id);
        send_message(sock, msg);
        if (loans_reset > 0) {
            snprintf(msg, sizeof(msg),
                     "%d pending loan(s) were unassigned and need to be re-assigned\n", loans_reset);
            send_message(sock, msg);
        }
    } else {
        snprintf(msg, sizeof(msg),
                 "Manager demoted to Employee successfully (new Employee ID: %d)\n", new_id);
        send_message(sock, msg);
    }
}

static void manage_user_roles(int sock) {
    char buf[BUFFER_SIZE];
    int choice, id;

    send_message(sock,
        "\n=== Manage User Roles ===\n"
        "1. Promote Employee to Manager\n"
        "2. Demote Manager to Employee\n"
        "Choice: ");
    if (!read_input(sock, buf, BUFFER_SIZE)) return;
    if (!parse_int(buf, &choice) || (choice != 1 && choice != 2)) {
        send_message(sock, "Invalid choice\n");
        return;
    }

    send_message(sock, choice == 1 ? "Enter employee ID to promote: "
                                   : "Enter manager ID to demote: ");
    if (!read_input(sock, buf, BUFFER_SIZE)) return;
    if (!parse_int(buf, &id) || id <= 0) {
        send_message(sock, "Invalid ID\n");
        return;
    }

    if (choice == 1) move_staff(sock, ROLE_EMPLOYEE, ROLE_MANAGER, id);
    else             move_staff(sock, ROLE_MANAGER, ROLE_EMPLOYEE, id);
}

void handle_admin(int sock, int aid) {
    char buffer[BUFFER_SIZE];

    for (;;) {
        send_message(sock,
            "\n=== Admin Menu ===\n"
            "1. Add New Bank Employee\n"
            "2. Modify Customer Details\n"
            "3. Modify Employee Details\n"
            "4. Manage User Roles\n"
            "5. Change Password\n"
            "6. Logout\n"
            "Choice: ");

        if (!read_input(sock, buffer, BUFFER_SIZE)) return;
        int choice;
        if (!parse_int(buffer, &choice)) choice = -1;

        switch (choice) {
            case 1: add_employee(sock); break;
            case 2: modify_account_details(sock, ROLE_CUSTOMER); break;
            case 3: modify_account_details(sock, ROLE_EMPLOYEE); break;
            case 4: manage_user_roles(sock); break;
            case 5: change_password(sock, ROLE_ADMIN, aid); break;
            case 6: return;
            default: send_message(sock, "Invalid choice\n");
        }
    }
}
