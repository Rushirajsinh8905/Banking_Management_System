# Multi-client TCP Banking Server

**C · Linux · TCP/IP sockets · POSIX threads · System V IPC · fcntl record locking · redo journal**

A banking system where many terminal clients manage accounts, transfer funds and process loans at the same time. The server uses Linux byte-range locks so clients working on different accounts never wait for each other, and a write-ahead redo journal so an interrupted transfer is finished after a crash.

Built for the **CS-513 System Software** mini project at IIIT Bangalore, using only system calls for files, sockets, locking, shared memory, semaphores and signals (no `FILE*`, no `fork`).

[Quick start](#quick-start) · [Try a transfer](#try-a-transfer) · [Architecture](#architecture) · [Concurrency and recovery](#how-concurrency-and-recovery-work) · [Tests](#tests) · [Limitations](#limitations)

> [!WARNING]
> Use the sample data on an isolated Linux machine or VM. The server listens on all IPv4 interfaces, stores passwords in plain text and sends traffic without TLS. Never use real credentials or financial data.

## Highlights

- **Record-level locking:** `fcntl(F_OFD_SETLKW)` byte-range locks on fixed-width rows, so different accounts update in parallel.
- **No transfer deadlocks:** a documented lock order; A→B and B→A transfers both lock the lower row offset first.
- **Crash recovery:** one `fsync`ed journal entry per multi-row change (transfer, loan approval, role change), replayed at start-up with strict validation.
- **One login per user:** session table in System V shared memory guarded by a System V semaphore.
- **Seven test suites:** functional, concurrency, probes, record locking, start-up safety, data integrity and fault injection.

## Quick start

Use Linux with GCC, GNU Make and a filesystem that supports open file description (OFD) locks (Linux 3.15 or later). On macOS or Windows, run the project inside a Linux VM and keep the source on the VM's **local** disk, not on a shared folder.

On Ubuntu or Debian, install the build tools and the Python test runner:

```bash
sudo apt update
sudo apt install build-essential python3
```

Build and start the server from the project root:

```bash
make                    # builds ./server and ./client (0 warnings)
./server                # listens on port 8080
```

In a second terminal, in the same directory:

```bash
./client 127.0.0.1 8080     # ./client alone uses the same defaults
```

If port 8080 is busy, use `./server 9000` with `./client 127.0.0.1 9000`. Stop the server with **Ctrl+C**.

| Task | Command |
|---|---|
| Print live server status | `kill -USR1 <server-pid>` |
| Reset all data to the sample data (**overwrites everything**) | `make setup` |
| Clear stale shared memory after `kill -9` | `make reset-ipc` (starting the server again also reuses it) |
| Remove build output | `make clean` |

New to Linux? The [Linux run guide](LINUX_RUN_GUIDE.md) covers setup, login, tests and common problems step by step.

## Try a transfer

With the sample data, open two clients and choose **1. Customer** in each.

1. Sign in as `customer1` in the first client and as `customer2` in the second. Both use `pass123`.
2. In the first client choose **4. Transfer Funds**, enter recipient ID `2` and send `100.00`.
3. Choose **1. View balance** in each client, and **9. Transaction history** to see the debit and the credit.

| Account | Before | After |
|---|---:|---:|
| customer1 | 1,000.00 | 900.00 |
| customer2 | 2,000.00 | 2,100.00 |
| **Combined** | **3,000.00** | **3,000.00** |

Now try to sign in as `customer1` from a third client while the first one is still connected: the server refuses the duplicate login.

## Roles and sample accounts

All demo passwords are `pass123`, except `alice` (`alice123`) and `bob` (`bob123`).

| Role | Usernames | What they can do |
|---|---|---|
| Customer | `customer1`, `customer2`, `alice`, `bob` | View balance, deposit, withdraw, transfer, apply for a loan, check loan status, change password, add feedback, transaction history |
| Employee | `employee1` | Add and modify customers, approve or reject loans, view assigned loans, view passbooks, close an account |
| Manager | `manager1` | Activate or deactivate accounts, assign loans to employees, review feedback |
| Admin | `admin1` | Add employees, modify customers and employees, promote or demote staff |

- **Account states:** `1` active, `0` deactivated (a manager can switch it back on), `2` closed by an employee. Closing is permanent and only allowed at a zero balance. The row is kept so ids are never reused and the passbook stays valid.
- **Amounts** accept at most two decimals (`10`, `10.5`, `10.50`). Anything else is refused.
- **Limits:** 100 simultaneous connections, 300 s idle timeout, 5 s grace on shutdown.

## Architecture

```mermaid
flowchart TD
    C["Terminal clients"] -->|TCP| S["Main thread: poll + accept"]
    SIG["Signal thread: sigwait"] -.->|wake pipe| S
    S --> W["One POSIX thread per client, max 100"]
    W --> A["Authentication and role menus"]
    A <--> I["Session table: System V shared memory + semaphore"]
    A --> R["records.c: row layouts"]
    R --> L["storage.c: OFD record locks"]
    L --> D["Fixed-width CSV files"]
    L --> J["Redo journal"]
    J -->|replay at start-up| D
    A --> P["Passbook: separate append"]
```

| Piece | Choice |
|---|---|
| Concurrency model | One POSIX thread per connection |
| Signals | One thread receives `SIGINT`/`SIGTERM`/`SIGQUIT`/`SIGHUP`/`SIGUSR1` with `sigwait`; `SIGPIPE` is ignored |
| Sessions | Shared memory key 9999, semaphore key 10000; a stale segment after `kill -9` is detected and reused |
| Storage | Fixed-width CSV rows (customers 160 bytes, loans/employees/managers/admins 128, feedback 288), locked and overwritten in place |
| Start order | Bind port, then claim the session table, then recover storage, then `listen`. A second server that fails any step never touches the data or journal |

## How concurrency and recovery work

### Record locks

Row *k* of a table starts at byte `k × row_length`, so a row is a byte range that can be locked on its own. Each operation opens its own file descriptor and locks only the rows it needs with `fcntl(F_OFD_SETLKW)`. OFD locks belong to one `open()` rather than to the process, so two threads of the same server really block each other, which classic POSIX locks cannot do.

1. **Find** the row without a lock.
2. **Lock** its byte range and **re-read** it, because it may have changed.
3. **Validate**, then write it in place with `pwrite` and `fsync`, then unlock.

Adding a row uses a separate one-byte *append lock* at offset `1<<40`, which serialises "choose the next id, check the username is unused, append". Removed rows become tombstones (`-<id>`), so ids are never reused.

### Deadlock avoidance

The rules are documented at the top of `storage.h`:

1. One table handle per file per operation.
2. Look up first (lock-free), then lock, then re-read.
3. Inside a table: append lock first, then rows in ascending offset order.
4. Between tables: `LOANS < CUSTOMERS < EMPLOYEES < MANAGERS < ADMINS < TRANSACTIONS < FEEDBACK`.
5. Never touch the network while holding a lock.

Opposite transfers A→B and B→A both lock the lower offset first, so there is no circular wait. The tests show behaviour; the deadlock argument rests on this ordering.

### Redo journal

A transfer changes two rows. If the server stopped after the debit, it needs enough information to finish the credit.

```
TX <id> <n>        followed by n lines  W <table> <offset> <len>  and the full new row
END <id>           the entry is fsynced here
                   rows are written in place and fsynced
DONE <id>          written last
```

1. Save the intended final rows in `data/journal.log` and call `fsync()`.
2. Write the rows at their offsets with `pwrite()` and sync the files.
3. Append a complete `DONE` marker.
4. At start-up, validate the journal and replay entries that have no `DONE` before accepting clients.

Replaying an entry writes the same bytes again, so doing it twice is harmless. Transfers, loan approval and staff role changes all use this path.

Recovery is strict. A torn tail is ignored, but an invalid table, width or offset, a malformed `DONE` marker, an unreadable file, or an older unfinished entry that would overwrite a newer finished one **stops start-up and keeps the journal**.

> [!IMPORTANT]
> If a write fails after the journal entry is durable, the server refuses further changes (fail-stop). Recovery completes the interrupted change on the next start, even though the client saw an error. Check both balances before retrying.

### ACID, honestly

| Property | How | Caveat |
|---|---|---|
| Atomicity | Journal entry per multi-row change | The passbook line is a separate write after the balance commit |
| Consistency | Input validation; total money preserved in the concurrency test | Money is a `double` limited to exact cents |
| Isolation | Row locks and re-read under lock | A listing is not a frozen snapshot of the whole table |
| Durability | `fsync` of journal, then data, before success is reported | Relies on the disk honouring `fsync` |

## Tests

Run the suites **one at a time, in a disposable copy**, and stop any running server first. The tests change data, and a second server cannot start while another one holds the session table.

> [!CAUTION]
> `make setup` overwrites the data files and deletes the recovery journal. Never run it to recover an interrupted transaction.

The functional and concurrency suites need a server on fresh data. In terminal 1:

```bash
make && make setup
./server 18080
```

In terminal 2:

```bash
python3 tests/functional.py 18080
```

Stop the server with **Ctrl+C**, repeat `make setup` and `./server 18080`, then run:

```bash
python3 tests/concurrency.py 18080 data
```

Stop the server again. The remaining suites start their own servers (fault injection needs GCC and GNU ld):

```bash
make setup
python3 tests/probes.py
python3 tests/record_locking.py
python3 tests/startup_safety.py
python3 tests/data_integrity.py
python3 tests/fault_injection.py
```

| Suite | Result | What it covers |
|---|---:|---|
| `functional.py` | 72/72 | Every menu of all four roles |
| `concurrency.py` | 100/100 transfers | 4 clients × 25 transfers; ledger rows and balances reconcile; total ₹11,000 unchanged |
| `probes.py` | 46/46 | Edge cases and stress checks |
| `record_locking.py` | 8/8 | A locked row blocks only itself; recovery of unfinished and finished entries |
| `startup_safety.py` | 8/8 | A failed second start leaves the journal alone; failed replay keeps it |
| `data_integrity.py` | 9/9 | Over-precise amounts refused; unreadable files stop start-up; `make setup` clears a stale journal |
| `fault_injection.py` | 22/22 | Short writes, I/O errors, torn or malformed markers, invalid or stale entries |

Fault injection simulates storage failures by wrapping `pwrite` and file reads at link time. Physical power loss is outside the test scope. Optionally build with `-fsanitize=address,undefined` for the functional test and `-fsanitize=thread` for the concurrency test; ThreadSanitizer reports two false alarms in `session_manager.c` because it cannot see the System V semaphore.

## Source guide

| File | Responsibility |
|---|---|
| [server.c](server.c) · [client.c](client.c) | Accept loop, one thread per client, graceful shutdown; terminal client with `poll()` |
| [signals.c](signals.c) | Signal thread using `sigwait` |
| [auth.c](auth.c) · [session_manager.c](session_manager.c) | Login, password change, single-session enforcement |
| [customer.c](customer.c) · [employee.c](employee.c) · [manager.c](manager.c) · [admin.c](admin.c) | The four role menus |
| [records.c](records.c) · [storage.c](storage.c) · [storage.h](storage.h) | Row layouts, record locks, append lock, journal commit and recovery |
| [utils.c](utils.c) | Socket I/O, logging, amount and field parsing |
| [tests/](tests/) | Python suites and the C fault-injection harness |
| `class_diagram.pdf` | Class diagram matching this code |

For version-by-version design notes see [CHANGES_RECORD_LOCKING.md](CHANGES_RECORD_LOCKING.md).

## Limitations

- **Platform:** Linux only (OFD locks). The server uses threads, not child processes.
- **Security:** plain-text passwords, no TLS, no login rate limiting.
- **Money:** amounts accept two decimals, but arithmetic uses `double`. Integer paise would avoid floating-point rounding.
- **Passbook:** history lines are written after the balance commit. A crash in between can leave the balance correct and the history incomplete.
- **Journal:** it grows until restart, and recovery looks up completed ids linearly. Recovery checks "offset not past end of file" entry by entry, so a bad later entry can stop start-up after earlier ones were applied; replaying them again is harmless.
- **Storage:** CSV files with linear scans, not a database. A free-text field longer than the row width is refused.
- **Capacity:** 100 connections is a configured ceiling, **not a load test**. No throughput benchmark has been published yet.

## Roadmap

- [ ] Benchmark whole-file locking (v3) against record-level locking (v4.4) and publish the numbers
- [ ] Salted password hashing (for example Argon2id) and TLS
- [ ] Integer-paise money type
- [ ] Put the passbook append inside the journal entry
- [ ] Request ids so a retried transfer cannot be applied twice
- [ ] Thread pool or `epoll` instead of a thread per client

## Version history

| Version | Summary |
|---|---|
| v3 | Whole-file locking, file rewritten on every change |
| v4 | Record-level OFD locks, fixed-width rows, redo journal |
| v4.1 | A failed second start can no longer empty the live journal; journal append mutex |
| v4.2 | Strict money input, read-error protection, offset validation |
| v4.3 | Partial-write recovery, fail-stop, invalid and stale journal detection |
| v4.4 | Strict `DONE` marker validation; whole-journal layout check before replay |

## Author

**Dabhi Rushirajsinh**, M.Tech CSE, IIIT Bangalore.

## License

No license file is included yet. Add one (for example MIT) before others reuse this code.
