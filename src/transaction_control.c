#include "database_engine.h"

#define MAX_SAVEPOINTS 32
typedef struct {
    char name[MAX_NAME_LEN];
    Database* snapshot;
} Savepoint;

static Savepoint g_savepoints[MAX_SAVEPOINTS];
static int g_savepoint_count = 0;

void clear_all_savepoints(void) {
    for (int i = 0; i < g_savepoint_count; i++) {
        destroy_database(g_savepoints[i].snapshot);
        g_savepoints[i].snapshot = NULL;
    }
    g_savepoint_count = 0;
}

bool execute_savepoint(const char* name) {
    if (!g_db) return report_database_error("not connected to any database");
    if (g_readonly) return report_database_error("cannot create savepoint in read-only mode");
    if (!name || !name[0]) return report_database_error("savepoint name required");

    int idx = -1;
    for (int i = 0; i < g_savepoint_count; i++) {
        if (!strcmp(g_savepoints[i].name, name)) {
            idx = i;
            break;
        }
    }
    if (idx < 0) {
        if (g_savepoint_count >= MAX_SAVEPOINTS) {
            return report_database_error("savepoint limit reached (%d)", MAX_SAVEPOINTS);
        }
        idx = g_savepoint_count;
    }
    /* Allocate the replacement before destroying the old snapshot so an OOM
       cannot leave a dangling pointer behind. */
    Database* copy = copy_database(g_db);
    if (!copy) return report_database_error("cannot allocate savepoint snapshot");
    if (idx == g_savepoint_count) g_savepoint_count++;
    destroy_database(g_savepoints[idx].snapshot);
    snprintf(g_savepoints[idx].name, sizeof(g_savepoints[idx].name), "%s", name);
    g_savepoints[idx].snapshot = copy;
    if (!g_silent_mode) printf("Savepoint %s created.\n", name);
    return true;
}

bool execute_rollback_savepoint(const char* name) {
    if (!g_db) return report_database_error("not connected to any database");
    if (g_readonly) return report_database_error("cannot rollback in read-only mode");
    if (!name || !name[0]) return report_database_error("savepoint name required");

    int idx = -1;
    for (int i = g_savepoint_count - 1; i >= 0; i--) {
        if (!strcmp(g_savepoints[i].name, name)) {
            idx = i;
            break;
        }
    }
    if (idx < 0) return report_database_error("savepoint does not exist: %s", name);

    Database* restored = copy_database(g_savepoints[idx].snapshot);
    if (!restored) return report_database_error("cannot allocate rollback snapshot");
    destroy_database(g_db);
    g_db = restored;
    undo_log_clear();

    for (int i = idx + 1; i < g_savepoint_count; i++) {
        destroy_database(g_savepoints[i].snapshot);
        g_savepoints[i].snapshot = NULL;
    }
    g_savepoint_count = idx + 1;
    if (!g_silent_mode) printf("Rollback to savepoint %s complete.\n", name);
    return true;
}

bool execute_release_savepoint(const char* name) {
    if (!name || !name[0]) return report_database_error("savepoint name required");
    int idx = -1;
    for (int i = g_savepoint_count - 1; i >= 0; i--) {
        if (!strcmp(g_savepoints[i].name, name)) {
            idx = i;
            break;
        }
    }
    if (idx < 0) return report_database_error("savepoint does not exist: %s", name);

    for (int i = idx; i < g_savepoint_count; i++) {
        destroy_database(g_savepoints[i].snapshot);
        g_savepoints[i].snapshot = NULL;
    }
    g_savepoint_count = idx;
    if (!g_silent_mode) printf("Savepoint %s released.\n", name);
    return true;
}

bool commit_transaction(void) {
    if (g_raft_role == RAFT_FOLLOWER) return report_database_error("follower nodes cannot commit transactions");
    if (g_readonly) return report_database_error("cannot commit in read-only mode");
    if (g_io_uncertain) return report_database_error("commit outcome uncertain; restart and inspect the database before writing");
    if (atomic_load(&g_backup_failed)) return report_database_error("backup unhealthy; run BACKUP before committing");
    if (!g_pending) {
        if (!g_silent_mode) puts("Commit complete. No pending changes.");
        return true;
    }
    if (g_generation == UINT64_MAX) return report_database_error("generation exhausted");
    for (int t = 0; t < g_db->table_count; t++) {
        Table* tbl = &g_db->tables[t];
        if ((tbl->dead_row_count >= 64 && tbl->dead_row_count > tbl->row_count / 2) ||
            (tbl->capacity >= 64 && tbl->capacity > tbl->row_count * 4)) {
            vacuum_table_storage(g_db, t, false, NULL, NULL);
        }
    }
    Database* committed = copy_database(g_db);
    if (!committed) return report_database_error("cannot allocate committed state");
    Image image, previous_image;
    if (!encode_database_snapshot(g_db, g_identity, g_generation + 1, &image)) {
        free(image.data); destroy_database(committed); return report_database_error("snapshot allocation or size limit failed");
    }
    memset(&previous_image, 0, sizeof(previous_image));
    if (!encode_database_snapshot(g_committed, g_identity, g_generation, &previous_image)) {
        free(image.data);
        free(previous_image.data);
        destroy_database(committed);
        return report_database_error("cannot preserve previous committed snapshot");
    }
    lock_snapshot_io();
    bool ok = !atomic_load(&g_backup_failed) &&
              publish_durable_snapshot(g_path, &image, true, &g_io_uncertain);
    if (ok && g_sync_replication) {
        ok = raft_ship_wal_sync(image.data, image.size);
        if (!ok) {
            bool rollback_uncertain = false;
            bool restored = publish_durable_snapshot(g_path, &previous_image, true, &rollback_uncertain);
            if (!restored || rollback_uncertain) g_io_uncertain = true;
        }
    }
    unlock_snapshot_io();
    free(image.data);
    free(previous_image.data);
    if (!ok) {
        destroy_database(committed);
        return report_database_error(g_io_uncertain ? "commit outcome uncertain; restart required; no success acknowledged" :
                      "commit failed; previous committed snapshot preserved, transaction remains pending");
    }
    destroy_database(g_committed); g_committed = committed;
    g_generation++; g_pending = false;
    clear_all_savepoints();
    undo_log_clear();
    if (!g_silent_mode) printf("Commit complete. Durable generation %llu.\n", (unsigned long long)g_generation);
    return true;
}

bool rollback_transaction(void) {
    if (g_readonly) return report_database_error("cannot rollback in read-only mode");
    if (g_io_uncertain) return report_database_error("commit outcome uncertain; restart required");
    if (!g_committed) return report_database_error("not connected to any database");
    if (g_undo_log.entry_count > 0 && g_db) {
        undo_log_rollback_all(g_db);
    } else {
        Database* restored = copy_database(g_committed);
        if (!restored) return report_database_error("cannot allocate rollback state");
        destroy_database(g_db); g_db = restored;
    }
    clear_all_savepoints();
    g_pending = false;
    if (!g_silent_mode) puts("Rollback complete.");
    return true;
}

bool execute_atomic_mutation(Parser* p, const char* command) {
    if (g_readonly) return report_database_error("database opened in read-only mode; mutations not allowed");
    if (g_io_uncertain || atomic_load(&g_backup_failed)) return report_database_error("writes blocked by storage/backup failure");
    bool is_dml = (!strcmp(command, "INSERT") || !strcmp(command, "UPDATE") || !strcmp(command, "DELETE"));
    Database* candidate = NULL;
    UndoEntry* undo_savepoint = NULL;
    if (is_dml) {
        candidate = g_db;
        undo_savepoint = g_undo_log.head;
    } else {
        candidate = copy_database(g_db);
        if (!candidate) return report_database_error("unable to allocate statement snapshot");
    }
    int before_errors = g_errors, affected = 0;
    bool ok = false;
    bool is_index_create = false;
    bool is_index_drop = false;
    bool is_trigger_create = false;
    bool is_trigger_drop = false;

    if (!strcmp(command, "CREATE")) {
        if (token_is_keyword(p, "INDEX") || token_is_keyword(p, "UNIQUE")) {
            is_index_create = true;
            bool unique = consume_keyword(p, "UNIQUE");
            if (!consume_keyword(p, "INDEX")) {
                ok = false;
            } else {
                ok = true;
                bool if_not_exists = false;
                if (consume_keyword(p, "IF")) {
                    if (!consume_keyword(p, "NOT") || !consume_keyword(p, "EXISTS")) ok = false;
                    else if_not_exists = true;
                }
                char idx_name[MAX_NAME_LEN], tbl_name[MAX_NAME_LEN], col_name[MAX_NAME_LEN];
                bool is_hnsw = false;
                int hnsw_metric = 0;
                if (ok && (!parse_identifier(p, idx_name) || !consume_keyword(p, "ON") ||
                           !parse_identifier(p, tbl_name))) {
                    ok = false;
                }
                if (ok && consume_keyword(p, "USING")) {
                    if (consume_keyword(p, "HNSW")) is_hnsw = true;
                    else ok = false;
                }
                if (ok && (!consume_token(p, TK_LP) || !parse_identifier(p, col_name) || !consume_token(p, TK_RP))) {
                    ok = false;
                }
                if (ok && !is_hnsw && consume_keyword(p, "USING")) {
                    if (consume_keyword(p, "HNSW")) is_hnsw = true;
                    else ok = false;
                }
                if (ok && is_hnsw && consume_keyword(p, "WITH")) {
                    if (consume_token(p, TK_LP)) {
                        if (consume_keyword(p, "METRIC") || consume_keyword(p, "DISTANCE")) {
                            consume_token(p, TK_EQ);
                            if (consume_keyword(p, "L2")) hnsw_metric = 1;
                            else consume_keyword(p, "COSINE");
                        }
                        consume_token(p, TK_RP);
                    }
                }
                if (ok && !consume_statement_end(p)) {
                    ok = false;
                } else if (ok) {
                    bool already_exists = false;
                    for (int i = 0; i < candidate->index_count; i++) {
                        if (!strcmp(candidate->indexes[i].name, idx_name)) { already_exists = true; break; }
                    }
                    if (already_exists && if_not_exists) {
                        ok = true;
                    } else if (is_hnsw) {
                        ok = execute_create_hnsw_index_in_db(candidate, idx_name, tbl_name, col_name, hnsw_metric);
                    } else {
                        ok = execute_create_index_in_db(candidate, idx_name, tbl_name, col_name, unique);
                    }
                }
            }
        } else if (token_is_keyword(p, "VIEW") || token_is_keyword(p, "OR")) {
            bool replace = false;
            if (consume_keyword(p, "OR")) {
                if (!consume_keyword(p, "REPLACE") || !consume_keyword(p, "VIEW")) ok = false;
                else replace = true;
            } else if (!consume_keyword(p, "VIEW")) ok = false;
            else ok = true;
            char view_name[MAX_NAME_LEN];
            if (ok && (!parse_identifier(p, view_name))) ok = false;
            if (ok && consume_token(p, TK_LP)) {
                while (p->kind != TK_RP && p->kind != TK_END) scan_next_token(p);
                consume_token(p, TK_RP);
            }
            if (ok && !consume_keyword(p, "AS")) ok = false;
            if (ok) {
                const char* qstart = p->cursor;
                if (p->token_start && p->token_start < qstart) qstart = p->token_start;
                char view_query[MAX_QUERY_LEN] = {0};
                snprintf(view_query, sizeof(view_query), "%s", qstart);
                size_t qlen = strlen(view_query);
                while (qlen > 0 && (view_query[qlen - 1] == ';' || is_sql_whitespace(view_query[qlen - 1]))) {
                    view_query[--qlen] = '\0';
                }
                while (p->kind != TK_SEMI && p->kind != TK_END) scan_next_token(p);
                if (p->kind == TK_SEMI) scan_next_token(p);
                ok = execute_create_view_in_db(candidate, view_name, view_query, replace);
            }
        } else if (token_is_keyword(p, "TRIGGER") || (token_is_keyword(p, "OR") && p->cursor && strstr(p->cursor, "TRIGGER"))) {
            is_trigger_create = true;
            bool replace = false;
            if (consume_keyword(p, "OR")) {
                if (!consume_keyword(p, "REPLACE") || !consume_keyword(p, "TRIGGER")) ok = false;
                else replace = true;
            } else if (!consume_keyword(p, "TRIGGER")) ok = false;
            else ok = true;
            bool if_not_exists = false;
            if (ok && consume_keyword(p, "IF")) {
                if (consume_keyword(p, "NOT") && consume_keyword(p, "EXISTS")) if_not_exists = true;
                else ok = false;
            }
            char trig_name[MAX_NAME_LEN] = {0};
            if (ok && !parse_identifier(p, trig_name)) ok = false;
            TriggerTime timing = TRIGGER_TIME_AFTER;
            if (ok) {
                if (consume_keyword(p, "BEFORE")) timing = TRIGGER_TIME_BEFORE;
                else if (consume_keyword(p, "AFTER")) timing = TRIGGER_TIME_AFTER;
                else ok = false;
            }
            TriggerEvent event = TRIGGER_EVENT_INSERT;
            if (ok) {
                if (consume_keyword(p, "INSERT")) event = TRIGGER_EVENT_INSERT;
                else if (consume_keyword(p, "UPDATE")) event = TRIGGER_EVENT_UPDATE;
                else if (consume_keyword(p, "DELETE")) event = TRIGGER_EVENT_DELETE;
                else ok = false;
            }
            char target_table[MAX_NAME_LEN] = {0};
            if (ok && (!consume_keyword(p, "ON") || !parse_identifier(p, target_table))) ok = false;
            if (ok && consume_keyword(p, "FOR")) {
                consume_keyword(p, "EACH");
                consume_keyword(p, "ROW");
            }
            char action_sql[MAX_QUERY_LEN] = {0};
            if (ok) {
                if (consume_keyword(p, "EXECUTE")) {
                    if (p->kind == TK_STRING || p->kind == TK_ID) {
                        snprintf(action_sql, sizeof(action_sql), "%s", p->text);
                        scan_next_token(p);
                    } else {
                        const char* rest = p->cursor;
                        if (p->token_start && p->token_start < rest) rest = p->token_start;
                        snprintf(action_sql, sizeof(action_sql), "%s", rest);
                    }
                } else if (consume_keyword(p, "BEGIN")) {
                    const char* bstart = p->cursor;
                    if (p->token_start && p->token_start < bstart) bstart = p->token_start;
                    const char* bend = strstr(bstart, "END");
                    if (bend) {
                        size_t blen = (size_t)(bend - bstart);
                        if (blen >= sizeof(action_sql)) blen = sizeof(action_sql) - 1;
                        memcpy(action_sql, bstart, blen);
                        action_sql[blen] = '\0';
                        p->cursor = bend + 3;
                        scan_next_token(p);
                    } else {
                        snprintf(action_sql, sizeof(action_sql), "%s", bstart);
                    }
                } else {
                    const char* rest = p->cursor;
                    if (p->token_start && p->token_start < rest) rest = p->token_start;
                    snprintf(action_sql, sizeof(action_sql), "%s", rest);
                }
            }
            size_t alen = strlen(action_sql);
            while (alen > 0 && (action_sql[alen - 1] == ';' || is_sql_whitespace(action_sql[alen - 1]))) {
                action_sql[--alen] = '\0';
            }
            while (p->kind != TK_SEMI && p->kind != TK_END) scan_next_token(p);
            if (p->kind == TK_SEMI) scan_next_token(p);
            if (ok) {
                if (if_not_exists && find_trigger_index(candidate, trig_name) >= 0) {
                    ok = true;
                } else {
                    ok = execute_create_trigger_in_db(candidate, trig_name, target_table, timing, event, action_sql, replace);
                }
            }
        } else {
            ok = execute_create_table(p, candidate);
        }
    } else if (!strcmp(command, "DROP")) {
        if (token_is_keyword(p, "INDEX")) {
            is_index_drop = true;
            consume_keyword(p, "INDEX");
            ok = true;
            bool if_exists = false;
            if (consume_keyword(p, "IF")) {
                if (!consume_keyword(p, "EXISTS")) ok = false;
                else if_exists = true;
            }
            char idx_name[MAX_NAME_LEN];
            if (ok && (!parse_identifier(p, idx_name) || !consume_statement_end(p))) {
                ok = false;
            } else if (ok) {
                bool found = false;
                for (int i = 0; i < candidate->index_count; i++) {
                    if (!strcmp(candidate->indexes[i].name, idx_name)) { found = true; break; }
                }
                if (!found && if_exists) {
                    if (g_network_user[0] && g_network_user_role != USER_ROLE_ADMIN)
                        ok = report_database_error("permission denied: DROP INDEX requires the ADMIN role");
                    else
                        ok = true;
                } else {
                    ok = execute_drop_index_in_db(candidate, idx_name);
                }
            }
        } else if (token_is_keyword(p, "VIEW")) {
            consume_keyword(p, "VIEW");
            ok = true;
            bool if_exists = false;
            if (consume_keyword(p, "IF")) {
                if (!consume_keyword(p, "EXISTS")) ok = false;
                else if_exists = true;
            }
            char view_name[MAX_NAME_LEN];
            if (ok && (!parse_identifier(p, view_name) || !consume_statement_end(p))) {
                ok = false;
            } else if (ok) {
                ok = execute_drop_view_in_db(candidate, view_name, if_exists);
            }
        } else if (token_is_keyword(p, "TRIGGER")) {
            is_trigger_drop = true;
            consume_keyword(p, "TRIGGER");
            ok = true;
            bool if_exists = false;
            if (consume_keyword(p, "IF")) {
                if (!consume_keyword(p, "EXISTS")) ok = false;
                else if_exists = true;
            }
            char trig_name[MAX_NAME_LEN];
            if (ok && (!parse_identifier(p, trig_name) || !consume_statement_end(p))) {
                ok = false;
            } else if (ok) {
                ok = execute_drop_trigger_in_db(candidate, trig_name, if_exists);
            }
        } else {
            ok = execute_drop_table(p, candidate);
        }
    } else if (!strcmp(command, "ALTER")) ok = execute_alter_table(p, candidate);
    else if (!strcmp(command, "TRUNCATE")) ok = execute_truncate_table(p, candidate);
    else if (!strcmp(command, "INSERT")) ok = execute_insert_row(p, candidate, &affected);
    else ok = execute_update_or_delete(p, candidate, !strcmp(command, "DELETE"), &affected);

    if (ok) ok = validate_relational_integrity(candidate);
    if (!ok) {
        if (is_dml) {
            undo_log_rollback_to(undo_savepoint, g_db);
        } else {
            destroy_database(candidate);
        }
        if (g_errors == before_errors) report_database_error("invalid or unsupported %s syntax/value; statement unchanged", command);
        return false;
    }
    if (!is_dml) {
        destroy_database(g_db); g_db = candidate;
        undo_log_clear();
    }
    g_pending = true;
    if (!g_silent_mode) {
        if (is_index_create) puts("Index created.");
        else if (is_index_drop) puts("Index dropped.");
        else if (is_trigger_create) puts("Trigger created.");
        else if (is_trigger_drop) puts("Trigger dropped.");
        else if (!strcmp(command, "CREATE")) puts("Table created.");
        else if (!strcmp(command, "DROP")) puts("Table dropped.");
        else if (!strcmp(command, "ALTER")) puts("Table altered.");
        else if (!strcmp(command, "TRUNCATE")) puts("Table truncated.");
        else if (!strcmp(command, "INSERT")) printf("%d row%s created.\n", affected, affected == 1 ? "" : "s");
        else printf("%d row%s %s.\n", affected, affected == 1 ? "" : "s",
                    !strcmp(command, "DELETE") ? "deleted" : "updated");
    }
    if (g_autocommit) return commit_transaction();
    return true;
}
