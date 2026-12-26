# v3 -> v4: whole-file locking replaced by RECORD locking

## What was wrong in v3
* every file had one `pthread_rwlock_t` + a whole-file `fcntl` lock;
* every change re-wrote the WHOLE csv (temp file + rename), so two customers using
  different accounts still waited for each other.

## What v4 does
* every row is locked alone: `fcntl(F_OFD_SETLKW)` byte-range lock on the row's bytes;
* rows have a fixed width (padded with spaces) so row k starts at `k * rec_len`
  (customers 160, loans 128, employees/managers/admins 128, feedback 288 bytes);
* a row is changed in place (`pwrite` + `fsync`), never by rewriting the file;
* adding a row / next id / unique username use a one-byte "append lock" at offset 1<<40;
* changes that touch several rows (transfer, loan approval, promote/demote) go through a
  redo journal `data/journal.log` -> all-or-nothing, completed after a crash at next start.

## WHERE the modifications are

| File | What changed |
|---|---|
| **storage.h / storage.c (NEW)** | whole record-locking layer: `tbl_open/close`, `tbl_lock_rec`, `tbl_lock_append`, `tbl_snapshot`, `tbl_read_rec`, `tbl_next_id`, `tbl_append_text`, `rec_set`, `rec_commit` (journal + in-place write), `storage_init` (normalise files to fixed width + journal recovery), `storage_close` |
| **utils.c / utils.h** | REMOVED: `db_rdlock/db_wrlock/db_unlock` (pthread file locks), `lock_file/unlock_file` (whole-file fcntl), `CsvRewrite` + `csv_rewrite_*`, `get_next_id_csv`, `append_line`. CHANGED: `log_transaction` now appends to the passbook through `tbl_append_text` |
| **records.c / records.h** | `role_db`->`role_tbl`; removed tmp-path/header helpers and `write_*_line`; removed `find_account_by_*`. NEW: `acct_find`, `acct_find_ap`, `acct_find_name`, `acct_lock`, `acct_read`, `acct_stage`, `acct_peek_id/name`, `acct_create`, `acct_rename_check`, `rec_stage_tombstone`, `loan_find/lock/stage/create`, `fb_find/lock/stage/create`, `rows_begin`, `row_next` |
| **auth.c** | `authenticate` (lock-free lookup), `change_password` (locks only that account row), `modify_account_details` (append lock for username uniqueness + that row) |
| **customer.c** | `view_balance` (shared lock on one row), `update_balance` (deposit/withdraw: one row), `transfer_funds` (two rows, ascending offset, one journal entry), `apply_loan` (append lock), `check_loan_status`, `add_feedback`, `view_transactions` |
| **employee.c** | `add_customer` (`acct_create`), `view_assigned_loans`, `process_loan` (loan row + customer row in ONE journal entry; `credit_customer` removed), `view_customer_transactions`, `close_account` (one row) |
| **manager.c** | `activate_account` (one row), `assign_loan` (one loan row), `view_feedback` (marks reviewed row by row) |
| **admin.c** | `add_employee` (`acct_create`), `unassign_pending_loans` (affected loan rows only), `move_staff` (promote/demote = tombstone + new row in one journal entry; `begin_remove_row`, `append_account` removed) |
| **server.c** | calls `storage_init()` before accepting clients (line ~245) |
| **Makefile / CMakeLists.txt** | `storage.c` added to the server sources |
| **tests/probes.py** | compile line includes `storage.c` |
| **tests/record_locking.py (NEW)** | proves: locked row blocks only itself, other rows are free, waiting op resumes, journal recovery, DONE entries not replayed, torn entry ignored |
| **README.md, LINUX_RUN_GUIDE.md** | concurrency section rewritten, limitations updated |

## Lock rules (also at the top of storage.h)
1. one `Table` (one `open()`) per file per operation;
2. look up first (lock-free), then lock the row, then re-read it under the lock;
3. inside a table: append lock first, then rows in ascending offset;
4. between tables: LOANS < CUSTOMERS < EMPLOYEES < MANAGERS < ADMINS < TRANSACTIONS < FEEDBACK;
5. never use the network while holding a lock.

## Test results (this build)
* functional.py 72/72; probes.py 46/46; concurrency.py 100/100 transfers, total 11000.00 preserved;
* record_locking.py 8/8; build with `-Wall -Wextra`: 0 warnings.

## Honest limits
* Linux only (OFD locks); passbook row is still a separate write after the balance commit
  (crash between them can lose the passbook line); journal grows until restart;
  data files are now space-padded CSV (still readable in any editor).


# v4 -> v4.1: start-up and journal hardening

| Problem found in review | Fix | Where |
| --- | --- | --- |
| `storage_init()` (replays and empties the journal) ran BEFORE `bind()` and the session check, so a second server that then failed on the port wiped the live server's journal | Storage is initialised only after `bind` and `init_session_manager()` succeed; `listen()` comes last so clients are refused until the server is ready | `server.c` main() |
| A failed journal replay was only logged, then the journal was emptied (change lost) | `recover_journal()` returns -1 if any replay write fails; the journal is kept and the server refuses to start | `storage.c` recover_journal() |
| Journal appends from several threads were not serialised (partial writes could interleave) | `jappend()` takes a mutex around the append (fsync stays outside) | `storage.c` |
| Makefile claimed macOS support; run guide and diagram still described v3 | Wording corrected, diagram regenerated (Storage replaces CsvRewrite) | `Makefile`, `LINUX_RUN_GUIDE.md`, `class_diagram.*` |

New test: `tests/startup_safety.py` (8 checks). Against v4 it fails the journal-untouched check.


# v4.1 -> v4.2: data-integrity fixes (found by an independent review, each reproduced first)

| Problem (reproduced) | Fix | Where |
| --- | --- | --- |
| A transfer of 0.005 was accepted: sender stayed 1000.00, receiver became 2000.01 (money created, total 11000.01) | Amounts must match `digits[.d|.dd]`; more than two decimals are refused; values are rounded to exact cents | `utils.c` parse_amount() (+ `-lm`) |
| An unreadable data file or journal was treated like a missing one, so start-up continued with an empty table | Only `ENOENT` means "missing"; any other read failure aborts start-up and keeps the file | `storage.c` normalise(), recover_journal() |
| After an uncertain commit failure (partly applied entry, failed fsync) later commits could be overwritten by the replay of the older entry | Fail-stop: after such a failure every further change is refused until restart (recovery runs at start-up) | `storage.c` rec_commit() |
| Replay trusted journal offsets | An entry is applied only if table, row width, offset (multiple of row width, not the header, not past the end of file) are valid; otherwise the journal is kept and start-up stops | `storage.c` recover_journal() |
| `make setup` left an old journal that was replayed over fresh data | `make setup` removes `data/journal.log` | `Makefile` |

New test: `tests/data_integrity.py` (9 checks). Against v4.1 it fails the rounding and `make setup` checks.

Still open (documented limits): the passbook line is a separate write after the balance commit;
money is stored as `double` (now limited to exact cents, but integer paise would be cleaner);
plain-text passwords. The fail-stop path was reviewed in code but has no automated test.


# v4.2 -> v4.3: recovery defects found by fault injection (each reproduced first)

| Problem (reproduced) | Fix | Where |
| --- | --- | --- |
| A short `pwrite()` followed by EIO on the FIRST row of a commit was treated as "nothing changed": the entry was cancelled with DONE, so recovery skipped it and a transfer lost money (total 2900 instead of 3000) | No "cancel" shortcut: after the journal entry is durable, ANY write failure leaves the entry unfinished, freezes all changes (fail-stop) and lets recovery complete it at the next start | `storage.c` rec_commit() |
| A journal entry naming a non-existent table was skipped like a torn tail, the server started and the journal was emptied | The parser tells a torn tail (data ended) from a complete but invalid entry; invalid entries abort start-up and keep the journal | `storage.c` parse_tx(), recover_journal() |
| An unfinished entry followed by a finished entry on the same row was replayed over the newer data | Recovery refuses to start in that case and keeps the journal (it cannot arise in normal operation; it means damage) | `storage.c` recover_journal() |

New test: `tests/fault_injection.py` (17 checks) with `tests/fault_harness.c`: it wraps `pwrite`/`lr_open` at link time to
inject short writes and EIO. The harness idea comes from an independent review.

Behaviour to know: when a commit fails after its journal entry is durable, the user sees an error but the change
is completed at the next restart (redo), not rolled back.


# v4.3 -> v4.4: completion-marker validation (found by an independent review)

| Problem (reproduced) | Fix | Where |
| --- | --- | --- |
| A crash while writing `DONE 10` could leave `DONE 1` (no newline); recovery read it as "entry 1 finished", skipped an unfinished transfer and emptied the journal (money lost). `DONE 1x` was accepted the same way | A marker counts only if it is exactly `DONE <digits>` + newline. A marker cut off at the end of the file is ignored (entry stays unfinished); a complete but malformed marker aborts start-up and keeps the journal | `storage.c` recover_journal() |
| A good entry could be applied before a later invalid entry stopped start-up | Table, row width and offset alignment of ALL unfinished entries are checked before anything is applied | `storage.c` recover_journal() |

Still incremental: the "offset not past the end of the file" check depends on the file size after earlier
replays, so it is done entry by entry; an earlier valid entry may therefore already be applied when a later
entry fails that one check. Replaying it again at the next start is harmless (same bytes).

New tests: F7-F9 in `tests/fault_injection.py` (now 22 checks).
Known cost: recovery looks up completed ids linearly (O(N^2) for N journal entries; about 0.9 s at 16,000 entries). The journal is emptied at every start, so this only matters after a very long run.
