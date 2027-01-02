#if (NGX_THREADS)
static void test_shard_end(ngx_http_cache_purge_shard_t *shard, ngx_int_t rc)
{
    ngx_http_cache_purge_shard_thread(shard, NULL);
    shard->rc = rc;
    shard->task->event.active = 0;
    ngx_http_cache_purge_shard_done(&shard->task->event);
}
#endif

int main(void)
{
    ngx_http_cache_purge_queue_t queue;
    ngx_http_cache_purge_main_conf_t conf;
    ngx_http_cache_purge_loc_conf_t location;
    ngx_http_cache_purge_work_t *work = &ngx_cache_purge_work;
    ngx_http_cache_purge_queue_item_t *first;
    ngx_http_cache_purge_path_t *path, *next;
    ngx_http_cache_purge_queue_stat_t snap;
    ngx_http_file_cache_t cache;
    ngx_http_request_t request;
    ngx_connection_t connection;
    ngx_cycle_t cycle;
    ngx_slab_pool_t slab;
    ngx_path_t root;
    ngx_str_t a = ngx_string("alpha*"), b = ngx_string("bravo*");
    ngx_str_t other = ngx_string("other*");
    void *main_conf[1], *loc_conf[1];
    unsigned i;
#if (NGX_THREADS)
    ngx_thread_task_t task;
#if (NGX_THREADS)
    ngx_http_cache_purge_shard_t shards[NGX_CACHE_PURGE_SHARDS];
    ngx_thread_task_t shard_tasks[NGX_CACHE_PURGE_SHARDS];
#endif
#endif

    memset(&queue, 0, sizeof(queue));
    memset(&conf, 0, sizeof(conf));
    memset(&location, 0, sizeof(location));
    memset(&cache, 0, sizeof(cache));
    memset(&request, 0, sizeof(request));
    memset(&connection, 0, sizeof(connection));
    memset(&cycle, 0, sizeof(cycle));
    memset(&slab, 0, sizeof(slab));
    memset(&root, 0, sizeof(root));
    ngx_queue_init(&queue.pending);
    ngx_queue_init(&queue.active);
    queue.shpool = &slab;
    queue.max_size = 2;

    /* The shared REFRESH limit spans workers and recovers abandoned credits. */
    assert(NGX_CACHE_PURGE_REFRESH_PROBES == 16);
    for (i = 0; i < 16; i++) {
        ngx_cache_purge_slot = i;
        queue.owners[i] = 1000 + i;
        assert(ngx_http_cache_purge_probe_credit(&queue, 1) == NGX_OK);
        assert(queue.probes[i] == 1 && !locked);
    }
    ngx_cache_purge_slot = 16;
    queue.owners[16] = 1016;
    assert(ngx_http_cache_purge_probe_credit(&queue, 1) == NGX_AGAIN);
    assert(queue.probes[16] == 0 && !locked);
    test_lock(&slab.mutex);
    assert(ngx_http_cache_purge_probe_credit(&queue, 1) == NGX_AGAIN);
    assert(queue.probes[16] == 0 && locked);
    test_unlock(&slab.mutex);
    ngx_cache_purge_slot = 0;
    assert(ngx_http_cache_purge_probe_credit(&queue, 0) == NGX_OK);
    assert(ngx_http_cache_purge_probe_credit(&queue, 0) == NGX_OK);
    assert(queue.probes[0] == 0 && !locked); /* no underflow on repeated cleanup */
    ngx_cache_purge_slot = 16;
    assert(ngx_http_cache_purge_probe_credit(&queue, 1) == NGX_OK);
    dead_pid = queue.owners[3];
    ngx_cache_purge_slot = 17;
    queue.owners[17] = 1017;
    assert(ngx_http_cache_purge_probe_credit(&queue, 1) == NGX_OK);
    assert(queue.probes[3] == 0 && queue.probes[17] == 1);
    dead_pid = 0;
    queue.owners[5] = 0;
    ngx_cache_purge_slot = 18;
    queue.owners[18] = 1018;
    assert(ngx_http_cache_purge_probe_credit(&queue, 1) == NGX_OK);
    assert(queue.probes[5] == 0 && queue.probes[18] == 1 && !locked);
    memset(queue.probes, 0, sizeof(queue.probes));
    memset(queue.owners, 0, sizeof(queue.owners));
    ngx_cache_purge_slot = 0;

    queue.owners[0] = ngx_pid;
    queue.epochs[0] = 1;
    conf.queue = &queue;
    work->conf = &conf;
    main_conf[0] = &conf;
    loc_conf[0] = &location;
    request.main_conf = main_conf;
    request.loc_conf = loc_conf;
    request.connection = &connection;
    cache.path = &root;
    ngx_str_set(&root.name, "/cache/a");
    ngx_str_set(&location.thread_pool_name, "cleanup");
    test_lock(&slab.mutex);
    path = ngx_http_cache_purge_path_get(&queue, &root.name);
    test_unlock(&slab.mutex);
    assert((uintptr_t) path->stats % 64 == 0 && path->stats_stride % 64 == 0);

    assert(ngx_http_cache_purge_enqueue(&request, &cache, &a, 0, NULL) == NGX_OK);
    first = ngx_queue_data(ngx_queue_head(&queue.pending),
                          ngx_http_cache_purge_queue_item_t, link);
    assert(ngx_http_cache_purge_enqueue(&request, &cache, &b, 0, NULL) == NGX_OK);
    for (i = 0; i < 10000; i++) {
        assert(ngx_http_cache_purge_enqueue(&request, &cache, &a, 0, NULL) == NGX_OK);
    }
    assert(queue.size == 2 && live == 3);
    assert(ngx_http_cache_purge_enqueue(&request, &cache, &other, 0, NULL) == NGX_AGAIN);
    yield_walk = 1;
    assert(ngx_http_cache_purge_process_queue(&cycle, 0) == NGX_BUSY);
    assert(work->item == first && queue.running == 1 && queue.size == 1);
    assert(ngx_str_rbtree_lookup(&path->rbtree, &first->node.str, 7) == &first->node);
    for (i = 0; i < 10000; i++) {
        assert(ngx_http_cache_purge_enqueue(&request, &cache, &a, 0, NULL) == NGX_OK);
    }
    assert(first->rerun && live == 3 && queue.size == 1);
    assert(ngx_http_cache_purge_enqueue(&request, &cache, &other, 0, NULL) == NGX_AGAIN);
    ngx_http_cache_purge_queue_status_snapshot(&queue, path, &snap);
    assert(!locked && snap.cache.deduplicated == 20000);
    assert(snap.cache.active == 1 && snap.cache.pending == 1 && snap.queue.full);
    yield_walk = 0;
    assert(ngx_http_cache_purge_process_queue(&cycle, 0) == NGX_AGAIN);
    assert(queue.size == 2 && queue.running == 0 && live == 3);
    assert(ngx_queue_data(ngx_queue_last(&queue.pending),
                         ngx_http_cache_purge_queue_item_t, link) == first);

#if (NGX_THREADS)
    memset(&task, 0, sizeof(task));
    work->task = &task;
    work->pool = (ngx_thread_pool_t *) &queue;
    reject_post = 1;
    assert(ngx_http_cache_purge_process_queue(&cycle, 0) == NGX_BUSY);
    assert(posts == 1 && !work->cursor.started && !task.event.active);
    reject_post = 2; /* cond_signal fails after setting active, before linking. */
    assert(ngx_http_cache_purge_process_queue(&cycle, 0) == NGX_BUSY);
    assert(posts == 2 && !work->cursor.started && !task.event.active);
    reject_post = 0;
    memset(shards, 0, sizeof(shards));
    memset(shard_tasks, 0, sizeof(shard_tasks));
    for (i = 0; i < NGX_CACHE_PURGE_SHARDS; i++) {
        shards[i].task = &shard_tasks[i];
        shard_tasks[i].event.data = &shards[i];
    }
    work->shards = shards;
    work->ctx.index = (ngx_http_cache_purge_index_t *) &queue;
    conf.index_pool = location.thread_pool_name;
    reject_post = 1;
    assert(ngx_http_cache_purge_process_queue(&cycle, 0) == NGX_BUSY);
    assert(posts == 3 && !work->cursor.started && work->shards_running == 0);
    assert(work->shards_active == 0 && !shard_tasks[0].event.active);
    reject_post = 0;
    post_limit = posts + 2;
    assert(ngx_http_cache_purge_process_queue(&cycle, 0) == NGX_DONE);
    assert(posts == 6 && work->cursor.started && work->bucket == 2);
    assert(work->shards_running == 2 && work->shards_active == 2);
    assert(shard_tasks[1].event.active && !shard_tasks[2].event.active);
    for (i = 0; i < 2; i++) {
        assert(shards[i].cursor.ctx == &shards[i].ctx);
        assert(shards[i].ctx.index == work->ctx.index && shards[i].ctx.bucket == i + 1);
    }
    scan_errors = 3;
    test_shard_end(&shards[0], NGX_OK);
    assert(posts == 7 && work->shards_running == 1 && work->bucket == 2 && resumed == 0);
    assert(work->ctx.scan_errors == 3 && work->shards_active == 1);
    scan_errors = 0;
    test_shard_end(&shards[1], NGX_OK);
    assert(posts == 8 && work->shards_running == 0 && work->bucket == 2 && resumed == 1);
    assert(!work->cursor.started && !work->cursor.complete && work->shards_active == 0);
    post_limit = 0;
    assert(ngx_http_cache_purge_process_queue(&cycle, 0) == NGX_DONE);
    assert(posts == 8 + NGX_CACHE_PURGE_SHARDS && work->cursor.started);
    assert(work->shards_running == NGX_CACHE_PURGE_SHARDS);
    assert(work->bucket == 2 + NGX_CACHE_PURGE_SHARDS && shards[0].ctx.bucket == 3);
    while (work->bucket < NGX_CACHE_PURGE_BUCKETS - 1) {
        i = work->bucket % NGX_CACHE_PURGE_SHARDS;
        posts = 0;
        test_shard_end(&shards[i], NGX_OK);
        assert(posts == 1 && shards[i].ctx.bucket == work->bucket && shard_tasks[i].event.active);
        assert(work->shards_running == NGX_CACHE_PURGE_SHARDS && resumed == 1);
    }
    posts = 0;
    test_shard_end(&shards[0], NGX_ABORT);
    assert(work->bucket == NGX_CACHE_PURGE_BUCKETS && !work->cursor.complete);
    for (i = 1; i < NGX_CACHE_PURGE_SHARDS; i++) {
        assert(work->shards_running == NGX_CACHE_PURGE_SHARDS - i && resumed == 1);
        test_shard_end(&shards[i], NGX_OK);
    }
    assert(posts == 0 && work->shards_running == 0 && work->shards_active == 0);
    assert(work->cursor.complete && resumed == 2 && work->ctx.scan_errors == 3);
    work->ctx.scan_errors = 0;
    {
        struct {
            void *index;
            ngx_http_cache_purge_shard_t *shards;
            ngx_str_t pool;
        } one_task[] = {
            { NULL, shards, ngx_string("cleanup") },
            { &queue, NULL, ngx_string("cleanup") },
            { &queue, shards, ngx_string("default") }
        };
        for (i = 0; i < sizeof(one_task) / sizeof(one_task[0]); i++) {
            work->cursor.started = 0;
            work->ctx.index = one_task[i].index;
            work->shards = one_task[i].shards;
            conf.index_pool = one_task[i].pool;
            assert(ngx_http_cache_purge_process_queue(&cycle, 0) == NGX_DONE);
            assert(posts == i + 1 && task.event.active);
            assert(work->shards_running == 0 && !shard_tasks[0].event.active);
            task.event.active = 0;
        }
    }
    work->ctx.index = NULL;
    work->cursor.started = work->cursor.complete = 1;
    work->pool = NULL;
#endif
    assert(ngx_http_cache_purge_process_queue(&cycle, 0) == NGX_AGAIN);
    assert(ngx_http_cache_purge_process_queue(&cycle, 0) == NGX_AGAIN);
    assert(queue.size == 0 && queue.running == 0 && live == 1);
    assert(path->rbtree.root == path->rbtree.sentinel);

    /* Failed passes retry with bounded backoff, without blocking fresh work. */
    scan_errors = 1;
    assert(ngx_http_cache_purge_enqueue(&request, &cache, &a, 0, NULL) == NGX_OK);
    assert(ngx_http_cache_purge_process_queue(&cycle, 0) == NGX_AGAIN);
    assert(ngx_http_cache_purge_process_queue(&cycle, 0) == NGX_BUSY);
    scan_errors = 0;
    assert(ngx_http_cache_purge_enqueue(&request, &cache, &b, 0, NULL) == NGX_OK);
    assert(ngx_http_cache_purge_process_queue(&cycle, 0) == NGX_AGAIN);
    scan_errors = 1;
    for (i = 0; i < 3; i++) {
        first = ngx_queue_data(ngx_queue_head(&queue.pending),
                              ngx_http_cache_purge_queue_item_t, link);
        ngx_current_msec = first->retry_at;
        assert(ngx_http_cache_purge_process_queue(&cycle, 0) == NGX_AGAIN);
    }
    assert(queue.size == 0 && queue.running == 0 && live == 1);
    ngx_http_cache_purge_queue_status_snapshot(&queue, path, &snap);
    assert(snap.cache.scan_errors == 4 && snap.cache.retries == 3
           && snap.cache.exhausted == 1);
    scan_errors = 0;

    /* Fast shutdown hands an incomplete task back without more filesystem work. */
    assert(ngx_http_cache_purge_enqueue(&request, &cache, &a, 0, NULL) == NGX_OK);
    yield_walk = 1;
    assert(ngx_http_cache_purge_process_queue(&cycle, 0) == NGX_BUSY);
    assert(ngx_http_cache_purge_process_queue(&cycle, 1) == NGX_AGAIN);
    assert(queue.size == 1 && queue.running == 0);
    assert(ngx_http_cache_purge_process_queue(&cycle, 0) == NGX_BUSY);
    work->item = NULL; /* lost process-local state after a simulated crash */
    dead_owner = 1;
    ngx_http_cache_purge_recover(&queue);
    assert(queue.running == 0 && queue.size == 1);
    dead_owner = 0;
    yield_walk = 0;
    assert(ngx_http_cache_purge_process_queue(&cycle, 0) == NGX_AGAIN);

    /* Sequence sampling never waits for a writer; byte counters exceed 32 bits. */
    ngx_http_cache_purge_stat_add(path, NGX_PURGE_DELETED_BYTES,
                                ((uint64_t) 1 << 32) + 3);
    ngx_http_cache_purge_queue_status_snapshot(&queue, path, &snap);
    assert(snap.cache.bytes == ((uint64_t) 1 << 32) + 3);
    assert(snap.cache.active == 0 && snap.cache.pending == 0);
    ngx_http_cache_purge_stats(path)->sequence++;
    ngx_http_cache_purge_queue_status_snapshot(&queue, path, &snap);
#if (NGX_PTR_SIZE == 4)
    assert(snap.cache.bytes == 0 && !locked);
#else
    assert(snap.cache.bytes == ((uint64_t) 1 << 32) + 3 && !locked);
#endif
    ngx_http_cache_purge_stats(path)->sequence++;

    /*
     * cache_purge_traffic_class counters: slots that fit the existing stride,
     * summed over process slots, scoped to one path, and never part of the
     * HIT/MISS totals.
     */
    {
        ngx_http_cache_purge_path_t  *other_path;
        ngx_str_t                     other_name = ngx_string("/cache/b");
        uint64_t                      hits, misses;
        ngx_uint_t                    c;

        assert(NGX_PURGE_CLASS_LAST == NGX_PURGE_METRICS - 1);
        assert(NGX_PURGE_CLASS_BASE + 2 * NGX_CACHE_PURGE_CLASSES
               == NGX_PURGE_METRICS);
        assert(sizeof(ngx_http_cache_purge_stats_t) <= 192);
#if (NGX_PTR_SIZE == 8)
        assert(path->stats_stride == 192);   /* the layout the SHM version guards */
#endif
        ngx_http_cache_purge_queue_status_snapshot(&queue, path, &snap);
        hits = snap.cache.hits;
        misses = snap.cache.misses;

        ngx_http_cache_purge_stat_add(path, NGX_PURGE_CLASS_BASE + 2 * 1, 4);
        ngx_http_cache_purge_stat_add(path, NGX_PURGE_CLASS_BASE + 2 * 1 + 1, 5);
        ngx_http_cache_purge_stat_add(path, NGX_PURGE_CLASS_BASE
                                      + 2 * (NGX_CACHE_PURGE_CLASSES - 1) + 1, 7);
        ngx_cache_purge_slot = 1;   /* another process adds to the same class slot */
        ngx_http_cache_purge_stat_add(path, NGX_PURGE_CLASS_BASE + 2 * 1, 6);
        ngx_cache_purge_slot = 0;
        ngx_http_cache_purge_queue_status_snapshot(&queue, path, &snap);
        assert(snap.cache.class_hits[1] == 10 && snap.cache.class_misses[1] == 5);
        assert(snap.cache.class_hits[0] == 0 && snap.cache.class_misses[0] == 0);
        assert(snap.cache.class_hits[2] == 0 && snap.cache.class_misses[2] == 7);
        assert(snap.cache.hits == hits && snap.cache.misses == misses);

        test_lock(&slab.mutex);
        other_path = ngx_http_cache_purge_path_get(&queue, &other_name);
        test_unlock(&slab.mutex);
        assert(other_path != NULL && other_path != path);
        ngx_http_cache_purge_queue_status_snapshot(&queue, other_path, &snap);
        for (c = 0; c < NGX_CACHE_PURGE_CLASSES; c++) {
            assert(snap.cache.class_hits[c] == 0 && snap.cache.class_misses[c] == 0);
        }

        /* Class counters saturate like every other counter. */
        ngx_http_cache_purge_stat_add(path, NGX_PURGE_CLASS_BASE, (uint64_t) -1);
        ngx_http_cache_purge_stat_add(path, NGX_PURGE_CLASS_BASE, 9);
        ngx_http_cache_purge_queue_status_snapshot(&queue, path, &snap);
        assert(snap.cache.class_hits[0] == (uint64_t) -1);
    }

    fail_alloc = 1;
    assert(ngx_http_cache_purge_enqueue(&request, &cache, &a, 0, NULL) == NGX_AGAIN);
    assert(queue.size == 0 && path->rbtree.root == path->rbtree.sentinel);
    ngx_quit = 1;
    assert(ngx_http_cache_purge_enqueue(&request, &cache, &a, 0, NULL) == NGX_ABORT);
    ngx_quit = 0;
    assert(ngx_http_cache_purge_process_queue(&cycle, 0) == NGX_OK);
    assert(!locked && ngx_queue_empty(&queue.pending) && ngx_queue_empty(&queue.active));
    for (path = queue.paths; path != NULL; path = next) {
        next = path->next;
        test_lock(&slab.mutex);
        test_free(&slab, path);
        test_unlock(&slab.mutex);
    }
    assert(live == 0);
    return 0;
}
