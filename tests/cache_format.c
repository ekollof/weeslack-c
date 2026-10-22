/* Offline test: message-cache format marker drops rows from older layouts. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <lmdb.h>

#include "../slack_cache.c"

struct t_weeslack_config weeslack_config;
static struct t_weechat_plugin api;
struct t_weechat_plugin *weechat_plugin = &api;

static void
put_row(MDB_txn *txn, MDB_dbi dbi, const char *key, const char *value)
{
    MDB_val k, v;

    k.mv_data = (void *)key;
    k.mv_size = strlen(key);
    v.mv_data = (void *)value;
    v.mv_size = strlen(value);
    assert(mdb_put(txn, dbi, &k, &v, 0) == 0);
}

static int
count_rows(MDB_env *env, MDB_dbi dbi)
{
    MDB_txn *txn;
    MDB_cursor *cur;
    MDB_val k, v;
    int rc, n = 0;

    assert(mdb_txn_begin(env, NULL, MDB_RDONLY, &txn) == 0);
    assert(mdb_cursor_open(txn, dbi, &cur) == 0);
    for (rc = mdb_cursor_get(cur, &k, &v, MDB_FIRST); rc == 0;
         rc = mdb_cursor_get(cur, &k, &v, MDB_NEXT))
        n++;
    mdb_cursor_close(cur);
    mdb_txn_abort(txn);
    return n;
}

int
main(void)
{
    char dir[] = "/tmp/weeslack-cache-test-XXXXXX";
    char path[256];
    MDB_env *env;
    MDB_txn *txn;
    MDB_dbi dbi;

    assert(mkdtemp(dir) != NULL);
    snprintf(path, sizeof(path), "%s/cache.lmdb", dir);

    assert(mdb_env_create(&env) == 0);
    assert(mdb_env_set_maxdbs(env, 8) == 0);
    assert(mdb_env_open(env, path, MDB_NOSUBDIR, 0600) == 0);

    /* Empty cache: marker written without touching rows. */
    assert(mdb_txn_begin(env, NULL, 0, &txn) == 0);
    assert(mdb_dbi_open(txn, NULL, 0, &dbi) == 0);
    assert(slack_cache_format_sync(txn, dbi) == 1);
    assert(mdb_txn_commit(txn) == 0);
    assert(count_rows(env, dbi) == 1);

    /* Rows from an older layout are dropped exactly once. */
    assert(mdb_txn_begin(env, NULL, 0, &txn) == 0);
    put_row(txn, dbi, "\1format", "1");
    put_row(txn, dbi, "C123-1700000000.000001", "{\"ts\":\"1700000000.000001\"}");
    put_row(txn, dbi, "C123-1700000001.000001", "{\"ts\":\"1700000001.000001\"}");
    assert(mdb_txn_commit(txn) == 0);

    assert(mdb_txn_begin(env, NULL, 0, &txn) == 0);
    assert(slack_cache_format_sync(txn, dbi) == 1);
    assert(mdb_txn_commit(txn) == 0);
    assert(count_rows(env, dbi) == 1);

    /* Current layout: existing rows survive a second open. */
    assert(mdb_txn_begin(env, NULL, 0, &txn) == 0);
    put_row(txn, dbi, "C123-1700000002.000001", "{\"ts\":\"1700000002.000001\"}");
    assert(mdb_txn_commit(txn) == 0);

    assert(mdb_txn_begin(env, NULL, 0, &txn) == 0);
    assert(slack_cache_format_sync(txn, dbi) == 1);
    assert(mdb_txn_commit(txn) == 0);
    assert(count_rows(env, dbi) == 2);

    mdb_env_close(env);
    snprintf(path, sizeof(path), "%s/cache.lmdb", dir);
    remove(path);
    rmdir(dir);
    printf("Cache: older message layout dropped once, current rows kept\n");
    return 0;
}
