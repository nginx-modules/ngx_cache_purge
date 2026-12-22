int main(void)
{
    ngx_http_cache_purge_work_t *work = &ngx_cache_purge_work;
    ngx_thread_task_t task = { { 0, 1 } };
    test_slab_t pool = { 0 };
    test_queue_t queue = { &pool, { 0 }, { 0 } };
    test_conf_t conf = { &queue };
    work->task = &task;
    work->event.timer_set = 1;
    work->item = work;
    work->cursor.path.data = work;
    ngx_http_cache_purge_exit_worker(NULL);
    assert(work->event.timer_set == 0);
    assert(finalized == 0 && freed == 0);
    assert(work->item == work && work->cursor.path.data == work);
    work->finished = 1;
    ngx_http_cache_purge_exit_worker(NULL);
    assert(finalized == 1 && freed == 1);
    assert(work->item == NULL && work->cursor.path.data == NULL);
    work->task = NULL;
    work->item = work;
    work->cursor.path.data = work;
    ngx_http_cache_purge_exit_worker(NULL);
    assert(finalized == 2 && freed == 2);
    {
        ngx_http_cache_purge_shard_t shards[NGX_CACHE_PURGE_BUCKETS] = {
            { { { work } , 0 } }, { { { NULL }, 0 } } };
        work->shards = shards;
        work->shards_active = 1;
        work->item = work;
        ngx_http_cache_purge_exit_worker(NULL);
        assert(finalized == 2 && freed == 2 && work->item == work);
        assert(shards[0].cursor.path.data == work);
        work->shards_active = 0;
        ngx_http_cache_purge_exit_worker(NULL);
        assert(finalized == 3 && freed == 3 && shards[0].cursor.path.data == NULL);
        work->shards = NULL;
    }
    assert(upgrade_checks == 0);
    work->conf = &conf;
    ngx_http_cache_purge_exit_worker(NULL);
    assert(upgrade_checks == 1);
    return 0;
}
