# PC/OpenData — Enterprise Fixes & Backport Guide

This document catalogs all security vulnerabilities, memory leaks, DoS vectors, concurrency data races, and functional defects remediated in this session. Each section provides the exact files modified, problem description, and implementation instructions for applying to the Enterprise (`ENT`) branch.

---

## Table of Contents
1. [Security & DoS Defenses](#1-security--dos-defenses)
   - [1.1 Stack Exhaustion via Deeply Nested JSON](#11-stack-exhaustion-via-deeply-nested-json)
   - [1.2 Buffer Pool Allocation DoS Loop](#12-buffer-pool-allocation-dos-loop)
   - [1.3 PostgreSQL Wire Protocol Statement Slot Exhaustion](#13-postgresql-wire-protocol-statement-slot-exhaustion)
   - [1.4 LDAP Distinguished Name Buffer Truncation](#14-ldap-distinguished-name-buffer-truncation)
2. [Buffer Overflows & Memory Safety](#2-buffer-overflows--memory-safety)
   - [2.1 High-Dimensional Vector Stack Overflow (1536-dim)](#21-high-dimensional-vector-stack-overflow-1536-dim)
   - [2.2 C API Vector Binding Bounds Validation](#22-c-api-vector-binding-bounds-validation)
   - [2.3 Text Editor Out-of-Bounds Memory Read](#23-text-editor-out-of-bounds-memory-read)
3. [Memory Leaks & Heap Management](#3-memory-leaks--heap-management)
   - [3.1 Non-Tail Temporary Table & CTE Memory Leaks](#31-non-tail-temporary-table--cte-memory-leaks)
   - [3.2 Windows Thread Pool Teardown Race / Use-After-Free](#32-windows-thread-pool-teardown-race--use-after-free)
4. [Concurrency & Multi-Threading](#4-concurrency--multi-threading)
   - [4.1 Trigger Recursion Depth Data Race](#41-trigger-recursion-depth-data-race)
5. [Data Recovery & Integrity](#5-data-recovery--integrity)
   - [5.1 Torn / Corrupted WAL Delta Replay Prevention](#51-torn--corrupted-wal-delta-replay-prevention)
   - [5.2 View Resolution Corruption in Table Mutation DDL](#52-view-resolution-corruption-in-table-mutation-ddl)
   - [5.3 Semicolon Grammar Tolerances](#53-semicolon-grammar-tolerances)
6. [Build System & Toolchain](#6-build-system--toolchain)
   - [6.1 CryptoAPI Base Linking on Windows](#61-cryptoapi-base-linking-on-windows)
   - [6.2 OpenSSL 3.0 EVP Hashing API](#62-openssl-30-evp-hashing-api)
   - [6.3 Linux Clang Hotpatch Variable Scoping](#63-linux-clang-hotpatch-variable-scoping)

---

## 1. Security & DoS Defenses

### 1.1 Stack Exhaustion via Deeply Nested JSON
- **Files Modified**: `src/json_csv_engine.c`
- **Issue**: `json_validate_object` and `json_validate_array` permitted unbounded recursion. Malicious JSON input with hundreds or thousands of nested brackets caused thread stack exhaustion (C00000FD stack overflow exception), immediately crashing the server.
- **Fix**: Added a recursion depth counter capped at 64 levels:
```c
static bool json_validate_value_depth(const char** p, int depth) {
    if (depth > 64) return false; /* Cap stack recursion */
    while (is_sql_whitespace(**p)) (*p)++;
    if (**p == '{') return json_validate_object_depth(p, depth + 1);
    if (**p == '[') return json_validate_array_depth(p, depth + 1);
    ...
}
```

### 1.2 Buffer Pool Allocation DoS Loop
- **Files Modified**: `src/paged_storage.c`
- **Issue**: In `buffer_pool_alloc_page`, when all pool frames were populated, allocating a new page triggered a full linear disk scan (`file_size / PAGE_SIZE`). On large databases, this caused an $O(N)$ synchronous I/O loop per allocation, freezing query execution.
- **Fix**: Check cached in-memory frames first ($O(1)$) and cap fallback disk scans to a maximum of 256 pages before expanding file storage:
```c
/* Check in-memory cached frames first */
for (int i = 0; i < bp->pool_size; i++) {
    if (bp->frames[i].page_id >= max_pages) max_pages = bp->frames[i].page_id + 1;
}
/* Bound disk search window */
uint32_t scan_limit = max_pages > 256 ? 256 : max_pages;
```

### 1.3 PostgreSQL Wire Protocol Statement Slot Exhaustion
- **Files Modified**: `src/server_network.c`
- **Issue**: In `process_pg_parse`, `alloc_prepared_stmt` allocated an active statement slot *prior* to validating statement name length, query length, or null termination. Sending malformed parse messages quickly consumed all 64 slots, blocking new prepared statements.
- **Fix**: Reorder validation logic so bounds checks occur before `alloc_prepared_stmt`:
```c
/* Validate statement name and query length bounds BEFORE allocating slot */
if (stmt_name_len >= sizeof(c->stmts[0].name) || query_len >= sizeof(c->stmts[0].query)) {
    wire_error(c, "prepared statement name or query exceeds maximum size");
    return;
}
PreparedStatement* stmt = alloc_prepared_stmt(c, stmt_name);
```

### 1.4 LDAP Distinguished Name Buffer Truncation
- **Files Modified**: `src/directory_auth.c`
- **Issue**: `authenticate_ldap_user` allocated fixed 256-byte stack buffers for `safe_dn` and 512 bytes for `filter`. Long DNs containing escaped RFC 4514 special characters (`\,`, `\+`, `\"`, `\\`, `\<`, `\>`, `\;`) were silently truncated, leading to authentication errors or injection risks.
- **Fix**: Expanded stack buffers to 1,536 bytes (`safe_dn`) and 2,048 bytes (`filter`) with strict `snprintf` length enforcement:
```c
char safe_dn[1536] = {0};
char filter[2048] = {0};
```

---

## 2. Buffer Overflows & Memory Safety

### 2.1 High-Dimensional Vector Stack Overflow (1536-dim)
- **Files Modified**: `src/database_engine.h`, `src/hnsw_index.c`, `src/sql_values.c`
- **Issue**: Distance calculation functions (`vector_cosine_distance`, `vector_l2_distance`) and `is_valid_column_value` declared local stack arrays with `float a[64]`. When handling modern embeddings (such as OpenAI 1536-dimensional vectors), reading past 64 elements led to stack truncation and memory corruption.
- **Fix**:
  1. Define `VECTOR_MAX_DIM` in `src/database_engine.h`:
     ```c
     #define VECTOR_MAX_DIM 1536
     ```
  2. Update `src/hnsw_index.c`:
     ```c
     #define HNSW_MAX_DIM VECTOR_MAX_DIM
     ```
  3. Expand local float buffers in `src/sql_values.c`:
     ```c
     float va[VECTOR_MAX_DIM], vb[VECTOR_MAX_DIM];
     int da = parse_vector_floats(a->text, va, VECTOR_MAX_DIM);
     int db = parse_vector_floats(b->text, vb, VECTOR_MAX_DIM);
     ```

### 2.2 C API Vector Binding Bounds Validation
- **Files Modified**: `src/opendata_api.c`
- **Issue**: `opendata_bind_vector` clamped dimensions to 64 and lacked string buffer boundary checks, causing silent truncation of vector literals.
- **Fix**: Validate that `dim <= VECTOR_MAX_DIM` and ensure formatted string lengths fit safely within destination buffers without truncation, returning `false` on overflow.

### 2.3 Text Editor Out-of-Bounds Memory Read
- **Files Modified**: `src/iris_editor.c`
- **Issue**: In `iris_feed_key`, printable character insertion performed `memcpy(next_buf, cur, (size_t)ed->cur_col)` without checking if `ed->cur_col` was within `[0, len]`. If cursor state drifted past the end of the line, `memcpy` read out of bounds.
- **Fix**: Add local clamping before computing buffer offsets:
```c
if (ed->cur_col < 0) ed->cur_col = 0;
if (ed->cur_col > (int)len) ed->cur_col = (int)len;
```

---

## 3. Memory Leaks & Heap Management

### 3.1 Non-Tail Temporary Table & CTE Memory Leaks
- **Files Modified**: `src/select_queries.c`
- **Issue**: Query execution cleanup loops assumed temporary tables (created for CTEs, derived tables, or JOIN view materializations) were always at the tail index (`g_db->table_count - 1`). If multiple temp tables were allocated or non-tail tables were registered, the cleanup loop failed to free them or corrupted the table catalog array.
- **Fix**: Search for the exact registered table index, release its allocated heap storage (`rows` and `columns`), and shift down subsequent catalog entries:
```c
for (int i = target_idx; i < g_db->table_count - 1; i++) {
    g_db->tables[i] = g_db->tables[i + 1];
}
g_db->table_count--;
```

### 3.2 Windows Thread Pool Teardown Race / Use-After-Free
- **Files Modified**: `src/thread_pool.c`
- **Issue**: `thread_pool_destroy` on Windows waited for worker threads with `WaitForSingleObject(pool->threads[i], 3000)`. If a worker thread took longer than 3 seconds, `DeleteCriticalSection(&pool->lock)` and `free(pool)` executed while the thread was still active, causing a use-after-free and crash.
- **Fix**: Use `INFINITE` timeout to ensure workers have completely terminated before freeing pool memory:
```c
for (int i = 0; i < pool->worker_count; i++) {
    if (pool->threads[i]) {
        WaitForSingleObject(pool->threads[i], INFINITE);
        CloseHandle(pool->threads[i]);
    }
}
DeleteCriticalSection(&pool->lock);
free(pool->threads);
free(pool->queue);
free(pool);
```

---

## 4. Concurrency & Multi-Threading

### 4.1 Trigger Recursion Depth Data Race
- **Files Modified**: `src/table_catalog.c`
- **Issue**: `g_trigger_depth` was defined as a shared global `static int`. Under concurrent client sessions, multiple worker threads executing triggers simultaneously modified this counter, corrupting recursion tracking and causing false "trigger recursion limit exceeded" errors.
- **Fix**: Mark the variable thread-local:
```c
THREAD_LOCAL static int g_trigger_depth = 0;
```

---

## 5. Data Recovery & Integrity

### 5.1 Torn / Corrupted WAL Delta Replay Prevention
- **Files Modified**: `src/wal_engine.c`
- **Issue**: During crash recovery, Pass 1 (scan pass) verified record CRC32 checksums, but Pass 2 (redo pass) did not re-verify `wal_record_crc32`. Torn writes or corrupted delta pages could be applied to tables.
- **Fix**: Enforce CRC32 checksum verification in Pass 2:
```c
if (wal_record_crc32(&hdr, buffer, hdr.length) != hdr.crc32) {
    ok = false;
    break;
}
```

### 5.2 View Resolution Corruption in Table Mutation DDL
- **Files Modified**: `src/schema_statements.c`, `src/select_queries.c`
- **Issue**: `resolve_statement_table` called `materialize_view_as_table`. When `ALTER TABLE`, `DROP TABLE`, `UPDATE`, or `DELETE` targeted a view, it materialized the view as a physical table in `g_db`, corrupting the catalog.
- **Fix**:
  - Removed `materialize_view_as_table` from `resolve_statement_table`.
  - Added dedicated view resolution within `execute_select_query_internal` and JOIN clauses, registering materialized views as tracked temporary tables.

### 5.3 Semicolon Grammar Tolerances
- **Files Modified**: `src/console_commands.c`, `src/transaction_control.c`
- **Issue**: `EXPLAIN`, `CREATE VIEW`, and `CREATE TRIGGER` strictly demanded a trailing semicolon (`consume_token(p, TK_SEMI)`), causing errors when statements were passed via CLI flags (`-e`) or without trailing semicolons.
- **Fix**: Replace strict semicolon consumption with optional checks:
```c
if (p->kind == TK_SEMI) scan_next_token(p);
```

---

## 6. Build System & Toolchain

### 6.1 CryptoAPI Base Linking on Windows
- **Files Modified**: `build-scripts/build.ps1`
- **Issue**: When building with `-WithoutTLS` on Windows, the linker failed with unresolved symbols (`CertOpenStore`, `CertCloseStore`, `CertEnumCertificatesInStore`). `tls_wallet.c` and `cluster_tls.c` utilize Windows CryptoAPI for certificate validation regardless of whether TLS networking is enabled.
- **Fix**: Added `-lcrypt32` to the unconditional base link arguments:
```powershell
$arguments += @("-lws2_32", "-ladvapi32", "-lbcrypt", "-lcrypt32")
```

### 6.2 OpenSSL 3.0 EVP Hashing API
- **Files Modified**: `src/sql_values.c`
- **Issue**: Under OpenSSL 3.0 on Linux, low-level hashing function `MD5(...)` is deprecated, triggering `-Werror,-Wdeprecated-declarations` compilation failure.
- **Fix**: Replaced `MD5(...)` with modern `EVP_Digest(data, len, digest, &dlen, EVP_md5(), NULL)`.

### 6.3 Linux Clang Hotpatch Variable Scoping
- **Files Modified**: `src/hotpatch.c`
- **Issue**: `g_launch_argc` is only consumed on Windows; on Linux it triggered `-Werror,-Wunused-but-set-global`.
- **Fix**: Enclosed `g_launch_argc` declaration and assignments within `#ifdef _WIN32`.

---

## Verification & Amalgamation Step

After applying these edits to the modular source files in `src/`, always regenerate the amalgamated distribution file:

```powershell
powershell -ExecutionPolicy Bypass -File build-scripts\amalgamate.ps1
```

Then execute the complete self-test validation suite:

```powershell
powershell -ExecutionPolicy Bypass -File build-scripts\build.ps1
```

Expected result:
```text
Summary: 13/13 suites passed | 3851 total checks verified | 0 failures
RESULT:  ALL SELF-TEST SUITES PASSED SUCCESSFULLY.
```
