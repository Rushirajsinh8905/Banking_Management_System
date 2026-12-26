#include "auth.h"
#include "common.h"
#include "records.h"
#include "session_manager.h"
#include "utils.h"

#include <stdio.h>
#include <string.h>

/* NOTE: the old version printed every username AND plaintext password it read
 * to the server console ("DEBUG: Read line ..."). Those debug prints were
 * removed - logging passwords is a serious security problem. */
int authenticate(int role, const char *username, const char *password, int *user_id) {
    if (!role_is_valid(role)) return AUTH_FAIL;

    AccountRecord rec;
    int found = acct_peek_name(role, username, &rec);      /* lock-free lookup */

    if (found != 1 || strcmp(rec.password, password) != 0) return AUTH_FAIL;
    if (role == ROLE_CUSTOMER && rec.active == ACCOUNT_CLOSED) return AUTH_CLOSED;
    if (role == ROLE_CUSTOMER && rec.active != ACCOUNT_ACTIVE) return AUTH_INACTIVE;

    if (!check_and_register_login(role, rec.id)) return AUTH_ALREADY_LOGGED_IN;

    *user_id = rec.id;
    return AUTH_OK;
}

void logout_user(int role, int user_id) {
    register_logout(role, user_id);
}

/* Works for all four roles (customers.csv has 5 columns, the others 3). */
void change_password(int sock, int role, int id) {
    char buf[BUFFER_SIZE];
    char old_pass[FIELD_MAX], new_pass[FIELD_MAX];

    send_message(sock, "Enter current password: ");
    if (!read_input(sock, buf, BUFFER_SIZE)) return;
    safe_copy(old_pass, buf, sizeof(old_pass));

    send_message(sock, "Enter new password: ");
    if (!read_input(sock, buf, BUFFER_SIZE)) return;
    if (!is_valid_field(buf)) {
        send_message(sock, "Invalid password (1-49 characters, no commas)\n");
        return;
    }
    safe_copy(new_pass, buf, sizeof(new_pass));

    /* Record lock: only THIS account's row is locked; every other user keeps working. */
    enum { P_OK, P_WRONG, P_IO } st = P_IO;
    Table t;
    if (tbl_open(&t, role_tbl(role)) == 0) {
        AccountRecord r;
        off_t off;
        if (acct_find(&t, role, id, &r, &off) == 1 && acct_lock(&t, role, off, id, &r) == 1) {
            if (strcmp(r.password, old_pass) != 0) {
                st = P_WRONG;
            } else {
                RecWrite w;
                safe_copy(r.password, new_pass, sizeof(r.password));
                if (acct_stage(&w, &t, role, off, &r) == 0 && rec_commit(&w, 1) == 0) st = P_OK;
            }
            tbl_unlock_rec(&t, off);
        }
        tbl_close(&t);
    }

    if (st == P_IO)         send_message(sock, "Error saving changes\n");
    else if (st == P_OK)    send_message(sock, "Password changed successfully\n");
    else                    send_message(sock, "Incorrect password\n");
}

/* Used by Employee (customers) and Admin (customers + employees).
 *
 * IMPORTANT FIX: the old version asked the user for the new username and
 * password *while holding the file lock*. A user who walked away at that
 * prompt blocked every other thread touching that file. Now we collect all
 * input first, and only then lock + rewrite. Network I/O never happens while
 * a lock is held. */
void modify_account_details(int sock, int role) {
    char buf[BUFFER_SIZE];
    char new_user[FIELD_MAX] = "", new_pass[FIELD_MAX] = "";
    int id;
    const char *label = role_name(role);

    snprintf(buf, sizeof(buf), "Enter %s ID: ", label);
    send_message(sock, buf);
    if (!read_input(sock, buf, BUFFER_SIZE)) return;
    if (!parse_int(buf, &id) || id <= 0) {
        send_message(sock, "Invalid ID\n");
        return;
    }

    int exists = acct_peek_id(role, id, NULL);
    if (exists != 1) {
        snprintf(buf, sizeof(buf), "%s not found\n", label);
        send_message(sock, buf);
        return;
    }

    send_message(sock, "New username (- to skip): ");
    if (!read_input(sock, buf, BUFFER_SIZE)) return;
    if (strcmp(buf, "-") != 0) {
        if (!is_valid_field(buf)) { send_message(sock, "Invalid username\n"); return; }
        safe_copy(new_user, buf, sizeof(new_user));
    }

    send_message(sock, "New password (- to skip): ");
    if (!read_input(sock, buf, BUFFER_SIZE)) return;
    if (strcmp(buf, "-") != 0) {
        if (!is_valid_field(buf)) { send_message(sock, "Invalid password\n"); return; }
        safe_copy(new_pass, buf, sizeof(new_pass));
    }

    if (!new_user[0] && !new_pass[0]) {
        send_message(sock, "Nothing to change\n");
        return;
    }

    /* The append lock makes "is the new username free?" and the rename one step
     * (account creation and other renames wait). Then ONLY this record is locked. */
    const char *result = "Error saving changes\n";
    Table t;
    if (tbl_open(&t, role_tbl(role)) != 0) {
        result = "Error opening file\n";
    } else {
        int have_append = 0;
        if (new_user[0]) {
            if (tbl_lock_append(&t) == 0) have_append = 1;
        }
        int taken = (new_user[0] && have_append) ? acct_rename_check(&t, role, new_user, id) : 0;
        if (new_user[0] && !have_append) {
            /* could not get the append lock: result stays "Error saving changes" */
        } else if (taken) {
            result = "Username already taken\n";
        } else {
            AccountRecord r;
            off_t off;
            int fr = have_append ? acct_find_ap(&t, role, id, &r, &off)   /* keeps the append lock */
                                 : acct_find(&t, role, id, &r, &off);
            if (fr != 1) {
                result = "Record disappeared, nothing changed\n";
            } else if (acct_lock(&t, role, off, id, &r) != 1) {
                result = "Record disappeared, nothing changed\n";
            } else {
                RecWrite w;
                if (new_user[0]) safe_copy(r.username, new_user, sizeof(r.username));
                if (new_pass[0]) safe_copy(r.password, new_pass, sizeof(r.password));
                if (acct_stage(&w, &t, role, off, &r) == 0 && rec_commit(&w, 1) == 0)
                    result = (role == ROLE_CUSTOMER) ? "Customer updated\n" : "Employee updated\n";
                tbl_unlock_rec(&t, off);
            }
        }
        if (have_append) tbl_unlock_append(&t);
        tbl_close(&t);
    }

    send_message(sock, result);
}
