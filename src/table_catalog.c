#include "database_engine.h"

void release_table_storage(Table* table) {
    if (table->storage) {
        if (atomic_fetch_sub(&table->storage->refcount, 1) == 1) {
            free(table->storage->rows);
            free(table->storage);
        }
        table->storage = NULL;
    }
    table->rows = NULL;
    table->capacity = 0;
}

bool allocate_table_storage(Table* table, int capacity) {
    release_table_storage(table);
    if (capacity <= 0) return true;
    RowStorage* s = malloc(sizeof(*s));
    if (!s) return false;
    s->rows = calloc((size_t)capacity, sizeof(Row));
    if (!s->rows) { free(s); return false; }
    atomic_init(&s->refcount, 1);
    s->capacity = capacity;
    table->storage = s;
    table->rows = s->rows;
    table->capacity = capacity;
    return true;
}

bool ensure_table_writable(Table* table) {
    if (!table->storage) {
        int cap = table->capacity > 0 ? table->capacity : 4;
        return allocate_table_storage(table, cap);
    }
    if (atomic_load(&table->storage->refcount) > 1) {
        RowStorage* old = table->storage;
        int cap = old->capacity > 0 ? old->capacity : 4;
        RowStorage* fresh = malloc(sizeof(*fresh));
        if (!fresh) return false;
        fresh->rows = calloc((size_t)cap, sizeof(Row));
        if (!fresh->rows) { free(fresh); return false; }
        if (table->row_count > 0 && old->rows) {
            memcpy(fresh->rows, old->rows, (size_t)table->row_count * sizeof(Row));
        }
        fresh->capacity = cap;
        atomic_init(&fresh->refcount, 1);
        /* Release this table's reference; free the storage when it hits zero so
           a concurrent release cannot strand the block. */
        if (atomic_fetch_sub(&old->refcount, 1) == 1) {
            free(old->rows);
            free(old);
        }
        table->storage = fresh;
        table->rows = fresh->rows;
        table->capacity = cap;
    }
    return true;
}

void destroy_database(Database* db) {
    if (!db) return;
    for (int t = 0; t < db->table_count; t++) release_table_storage(&db->tables[t]);
    for (int i = 0; i < db->index_count; i++) {
        if (db->indexes[i].is_hnsw) {
            hnsw_index_destroy(&db->indexes[i]);
        } else if (db->indexes[i].entries) {
            free(db->indexes[i].entries);
            db->indexes[i].entries = NULL;
        }
    }
    free(db);
}

Database* copy_database(const Database* source) {
    Database* copy = calloc(1, sizeof(*copy));
    if (!copy) return NULL;
    copy->table_count = source->table_count;
    copy->user_count = source->user_count;
    memcpy(copy->users, source->users, (size_t)source->user_count * sizeof(UserAccount));
    copy->grant_count = source->grant_count;
    memcpy(copy->grants, source->grants, (size_t)source->grant_count * sizeof(TableGrant));
    copy->view_count = source->view_count;
    memcpy(copy->views, source->views, (size_t)source->view_count * sizeof(ViewDef));
    copy->trigger_count = source->trigger_count;
    memcpy(copy->triggers, source->triggers, (size_t)source->trigger_count * sizeof(TriggerDef));
    for (int t = 0; t < source->table_count; t++) {
        Table* dest = &copy->tables[t];
        *dest = source->tables[t];
        if (dest->storage) {
            atomic_fetch_add(&dest->storage->refcount, 1);
        }
    }
    copy->index_count = source->index_count;
    for (int i = 0; i < source->index_count; i++) {
        copy->indexes[i] = source->indexes[i];
        if (source->indexes[i].is_hnsw && source->indexes[i].hnsw_graph) {
            copy->indexes[i].hnsw_graph = hnsw_index_copy(source->indexes[i].hnsw_graph);
            copy->indexes[i].entries = NULL;
        } else if (source->indexes[i].capacity > 0 && source->indexes[i].entries) {
            copy->indexes[i].entries = malloc((size_t)source->indexes[i].capacity * sizeof(IndexEntry));
            if (copy->indexes[i].entries) {
                memcpy(copy->indexes[i].entries, source->indexes[i].entries,
                       (size_t)source->indexes[i].entry_count * sizeof(IndexEntry));
            } else {
                copy->indexes[i].capacity = 0;
                copy->indexes[i].entry_count = 0;
            }
        } else {
            copy->indexes[i].entries = NULL;
        }
    }
    return copy;
}

int find_table_index(const Database* db, const char* name) {
    for (int t = 0; t < db->table_count; t++)
        if (strcmp(db->tables[t].name, name) == 0) return t;
    return -1;
}

int find_view_index(const Database* db, const char* name) {
    if (!db || !name) return -1;
    for (int v = 0; v < db->view_count; v++)
        if (strcmp(db->views[v].name, name) == 0) return v;
    return -1;
}

bool execute_create_view_in_db(Database* db, const char* name, const char* query, bool replace) {
    if (!db || !name || !query) return false;
    int existing = find_view_index(db, name);
    if (existing >= 0) {
        if (!replace) return report_database_error("view %s already exists", name);
        snprintf(db->views[existing].query, sizeof(db->views[existing].query), "%s", query);
        return true;
    }
    if (find_table_index(db, name) >= 0) {
        return report_database_error("a table named %s already exists", name);
    }
    if (db->view_count >= MAX_VIEWS) {
        return report_database_error("view limit (%d) reached", MAX_VIEWS);
    }
    snprintf(db->views[db->view_count].name, sizeof(db->views[0].name), "%s", name);
    snprintf(db->views[db->view_count].query, sizeof(db->views[0].query), "%s", query);
    db->view_count++;
    return true;
}

bool execute_drop_view_in_db(Database* db, const char* name, bool if_exists) {
    if (!db || !name) return false;
    int idx = find_view_index(db, name);
    if (idx < 0) {
        if (if_exists) return true;
        return report_database_error("view %s does not exist", name);
    }
    for (int i = idx; i + 1 < db->view_count; i++) {
        db->views[i] = db->views[i + 1];
    }
    db->view_count--;
    return true;
}

Table* materialize_view_as_table(Database* db, const ViewDef* view) {
    if (!db || !view) return NULL;
    Parser vp = {0};
    vp.cursor = view->query;
    scan_next_token(&vp);
    QueryResultCapture capture = {0};
    capture.silent = true;
    QueryResultCapture* prev = g_result_capture;
    g_result_capture = &capture;
    bool ok = false;
    if (consume_keyword(&vp, "SELECT")) {
        ok = execute_select_query(&vp);
    } else if (consume_keyword(&vp, "WITH")) {
        ok = execute_with_query(&vp);
    }
    g_result_capture = prev;
    if (!ok) {
        free(capture.rows);
        return NULL;
    }
    Table* t = calloc(1, sizeof(*t));
    if (!t) { free(capture.rows); return NULL; }
    snprintf(t->name, sizeof(t->name), "%s", view->name);
    t->col_count = capture.col_count;
    for (int c = 0; c < capture.col_count; c++) {
        snprintf(t->columns[c].name, sizeof(t->columns[c].name), "%s", capture.col_names[c]);
        t->columns[c].type = TYPE_VARCHAR2;
        t->columns[c].size = 255;
        t->columns[c].nullable = true;
    }
    if (!allocate_table_storage(t, capture.row_count > 0 ? capture.row_count : 16)) {
        free(t); free(capture.rows); return NULL;
    }
    for (int r = 0; r < capture.row_count; r++) {
        t->rows[r] = (Row){0};
        for (int c = 0; c < capture.col_count; c++) {
            t->rows[r].values[c] = capture.rows[r][c];
        }
    }
    t->row_count = capture.row_count;
    free(capture.rows);
    if (db->table_count >= MAX_TABLES) {
        release_table_storage(t); free(t); return NULL;
    }
    db->tables[db->table_count++] = *t;
    free(t);
    return &db->tables[db->table_count - 1];
}

int find_column_index(const Table* table, const char* name) {
    if (!table) return -1;
    for (int c = 0; c < table->col_count; c++)
        if (strcmp(table->columns[c].name, name) == 0) return c;
    return -1;
}

bool reserve_insert_capacity(Table* table) {
    if (table->row_count >= MAX_ROWS) return report_database_error("row limit (%d) reached for table %s", MAX_ROWS, table->name);
    if (!ensure_table_writable(table)) return report_database_error("unable to allocate row storage");
    if (table->row_count < table->capacity) return true;
    int old_cap = table->capacity;
    int capacity = table->capacity ? table->capacity * 2 : 4;
    if (capacity > MAX_ROWS) capacity = MAX_ROWS;
    Row* rows = realloc(table->storage->rows, (size_t)capacity * sizeof(Row));
    if (!rows) return report_database_error("unable to allocate row storage");
    if (capacity > old_cap) {
        memset(rows + old_cap, 0, (size_t)(capacity - old_cap) * sizeof(Row));
    }
    table->storage->rows = rows;
    table->storage->capacity = capacity;
    table->rows = rows;
    table->capacity = capacity;
    return true;
}

bool vacuum_table_storage(Database* db, int table_idx, bool full, size_t* out_freed_bytes, int* out_reclaimed_versions) {
    if (!db || table_idx < 0 || table_idx >= db->table_count) return false;
    Table* tbl = &db->tables[table_idx];
    size_t freed_bytes = 0;
    int reclaimed = tbl->dead_row_count;
    tbl->total_vacuumed_rows += (uint64_t)reclaimed;
    tbl->dead_row_count = 0;
    tbl->last_vacuum_gen = g_generation;

    int min_cap = full ? 4 : 16;
    int target_cap = tbl->row_count > min_cap ? tbl->row_count : min_cap;
    if (tbl->storage && (tbl->capacity > target_cap || atomic_load(&tbl->storage->refcount) > 1)) {
        int old_cap = tbl->capacity;
        if (!ensure_table_writable(tbl)) return report_database_error("unable to allocate row storage during VACUUM");
        if (tbl->capacity > target_cap) {
            Row* shrunk = (Row*)realloc(tbl->rows, (size_t)target_cap * sizeof(Row));
            if (shrunk) {
                if (old_cap > target_cap) {
                    freed_bytes += (size_t)(old_cap - target_cap) * sizeof(Row);
                }
                tbl->rows = shrunk;
                tbl->storage->rows = shrunk;
                tbl->storage->capacity = target_cap;
                tbl->capacity = target_cap;
            }
        }
    }

    for (int i = 0; i < db->index_count; i++) {
        SecondaryIndex* idx = &db->indexes[i];
        if (!strcmp(idx->table_name, tbl->name)) {
            if (idx->is_hnsw) {
                hnsw_index_build(idx, tbl, idx->col_idx);
            } else {
                int old_idx_cap = idx->capacity;
                build_secondary_index(idx, tbl, idx->col_idx);
                if (old_idx_cap > idx->capacity) {
                    freed_bytes += (size_t)(old_idx_cap - idx->capacity) * sizeof(IndexEntry);
                }
            }
        }
    }

    if (out_freed_bytes) *out_freed_bytes = freed_bytes;
    if (out_reclaimed_versions) *out_reclaimed_versions = reclaimed;
    return true;
}

bool g_autovacuum_enabled = true;
double g_autovacuum_threshold = 0.20;

int run_autovacuum_sweep(Database* db) {
    if (!g_autovacuum_enabled || !db || g_readonly) return 0;
    int vacuumed = 0;
    for (int t = 0; t < db->table_count; t++) {
        Table* tbl = &db->tables[t];
        int total = tbl->row_count + tbl->dead_row_count;
        if (tbl->dead_row_count >= 16 && total > 0 &&
            ((double)tbl->dead_row_count / (double)total) >= g_autovacuum_threshold) {
            size_t freed = 0;
            int reclaimed = 0;
            if (vacuum_table_storage(db, t, false, &freed, &reclaimed)) {
                vacuumed++;
            }
        }
    }
    return vacuumed;
}

static int str_ci_cmp(const char* a, const char* b) {
    if (!a && !b) return 0;
    if (!a) return -1;
    if (!b) return 1;
    while (*a && *b) {
        char ca = uppercase_ascii(*a);
        char cb = uppercase_ascii(*b);
        if (ca != cb) return (int)((unsigned char)ca - (unsigned char)cb);
        a++; b++;
    }
    return (int)((unsigned char)uppercase_ascii(*a) - (unsigned char)uppercase_ascii(*b));
}

THREAD_LOCAL static int g_trigger_depth = 0;

int find_trigger_index(const Database* db, const char* name) {
    if (!db || !name) return -1;
    for (int i = 0; i < db->trigger_count; i++) {
        if (!str_ci_cmp(db->triggers[i].name, name)) return i;
    }
    return -1;
}

bool execute_create_trigger_in_db(Database* db, const char* name, const char* table_name,
                                  TriggerTime timing, TriggerEvent event, const char* action_sql, bool replace) {
    if (!db || !name || !table_name || !action_sql) return false;
    int existing = find_trigger_index(db, name);
    if (existing >= 0) {
        if (!replace) return report_database_error("trigger '%s' already exists", name);
        snprintf(db->triggers[existing].table_name, sizeof(db->triggers[0].table_name), "%s", table_name);
        db->triggers[existing].timing = timing;
        db->triggers[existing].event = event;
        snprintf(db->triggers[existing].action_sql, sizeof(db->triggers[0].action_sql), "%s", action_sql);
        db->triggers[existing].enabled = true;
        return true;
    }
    if (db->trigger_count >= MAX_TRIGGERS) {
        return report_database_error("trigger limit (%d) reached", MAX_TRIGGERS);
    }
    int idx = db->trigger_count++;
    snprintf(db->triggers[idx].name, sizeof(db->triggers[0].name), "%s", name);
    snprintf(db->triggers[idx].table_name, sizeof(db->triggers[0].table_name), "%s", table_name);
    db->triggers[idx].timing = timing;
    db->triggers[idx].event = event;
    snprintf(db->triggers[idx].action_sql, sizeof(db->triggers[0].action_sql), "%s", action_sql);
    db->triggers[idx].enabled = true;
    return true;
}

bool execute_drop_trigger_in_db(Database* db, const char* name, bool if_exists) {
    if (!db || !name) return false;
    int idx = find_trigger_index(db, name);
    if (idx < 0) {
        if (if_exists) return true;
        return report_database_error("trigger '%s' does not exist", name);
    }
    for (int i = idx; i + 1 < db->trigger_count; i++) {
        db->triggers[i] = db->triggers[i + 1];
    }
    db->trigger_count--;
    return true;
}

void fire_table_triggers(Database* db, const char* table_name, TriggerTime timing, TriggerEvent event) {
    if (!db || !table_name || g_trigger_depth >= 8) return;
    g_trigger_depth++;
    for (int i = 0; i < db->trigger_count; i++) {
        const TriggerDef* trig = &db->triggers[i];
        if (trig->enabled && trig->timing == timing && (trig->event & event) &&
            !str_ci_cmp(trig->table_name, table_name)) {
            bool quit = false;
            execute_console_statement(trig->action_sql, &quit);
        }
    }
    g_trigger_depth--;
}
