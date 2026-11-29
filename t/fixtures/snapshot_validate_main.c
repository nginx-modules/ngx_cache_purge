/*
 * Native validation matrix for the restorable-snapshot temporary model.
 * Built by native_helpers.t: the shim, the generation state types, the
 * namespace struct and the extracted production bodies precede this file.
 */

static ngx_http_cache_purge_namespace_t  fixture_ns;
static ngx_shm_zone_t                    fixture_zone;

static u_char  image[16384];
static size_t  image_len;

static void
image_reset(void)
{
    memset(image, 0, sizeof(image));
    image_len = 0;
}

static void
image_put(const void *data, size_t len)
{
    assert(image_len + len <= sizeof(image));
    memcpy(image + image_len, data, len);
    image_len += len;
}

/* Assemble the committed format: header, namespace, rules, CRC32. */
static void
image_build(unsigned count, const char *epoch, uint64_t baseline,
    uint64_t serial, const char *ns_name)
{
    u_char    hdr[NGX_CACHE_PURGE_STATE_HEADER];
    u_char   *p;

    image_reset();
    memset(hdr, 0, sizeof(hdr));
    p = ngx_http_cache_purge_put32(hdr, NGX_CACHE_PURGE_STATE_MAGIC);
    p = ngx_http_cache_purge_put32(p, NGX_CACHE_PURGE_STATE_VERSION);
    p = ngx_http_cache_purge_put32(p, (uint32_t) strlen(ns_name));
    p = ngx_http_cache_purge_put32(p, count);
    p += 8;
    memcpy(p, epoch, 10);
    p += 10;
    p += 6;
    p = ngx_http_cache_purge_put64(p, baseline);
    p = ngx_http_cache_purge_put64(p, serial);
    /* checksum field and the trailing reserved word stay zero */
    image_put(hdr, sizeof(hdr));
    image_put(ns_name, strlen(ns_name));
}

static void
image_rule(unsigned kind, const char *key, uint64_t generation)
{
    u_char   hdr[11];
    u_char  *p;
    size_t   len;

    len = strlen(key);
    assert(len > 0 && len <= NGX_CACHE_PURGE_LOGICAL_KEY_MAX);
    hdr[0] = (u_char) kind;
    hdr[1] = (u_char) (len >> 8);
    hdr[2] = (u_char) len;
    p = ngx_http_cache_purge_put64(hdr + 3, generation);
    assert(p == hdr + 11);
    image_put(hdr, sizeof(hdr));
    image_put(key, len);
}

static void
image_fix_crc(void)
{
    uint32_t crc;

    memset(image + NGX_CACHE_PURGE_STATE_CRC, 0, 4);
    crc = 0xffffffffu;
    crc = fixture_crc_step(crc, image, image_len);
    crc ^= 0xffffffffu;
    (void) ngx_http_cache_purge_put32(image + NGX_CACHE_PURGE_STATE_CRC, crc);
}

/* The canonical restorable image: two rules, serial 2, epoch 0000000001.
 * A prefix rule persists without its trailing '*' marker: the committed
 * format stores the selector trie path exactly as the writer walked it. */
static void
build_valid(void)
{
    image_build(2, "0000000001", 1, 2, "images");
    image_rule(0, "/a", 2);
    image_rule(1, "/", 2);
    image_fix_crc();
}

static int
expect_refusal(const char *name, const char *expected,
    void (*mutate)(void), int fix_crc)
{
    ngx_http_cache_purge_snapshot_model_t  model;
    const char    *refusal;
    ngx_int_t      rc;
    unsigned       logs;

    build_valid();
    mutate();
    if (fix_crc) {
        image_fix_crc();
    }

    memset(&model, 0xAA, sizeof(model));
    refusal = NULL;
    logs = fixture_log_count;

    rc = ngx_http_cache_purge_snapshot_validate(&fixture_ns, image, image_len,
                                                &model, &refusal);
    assert(rc == NGX_DECLINED);
    assert(refusal != NULL && strcmp(refusal, expected) == 0);
    assert(model.count == 0 && model.entries == NULL);
    assert(fixture_log_count == logs + 1);
    puts(name);
    return 1;
}

/* --- mutations --------------------------------------------------------- */

/* Second rule offset: header(64) + "images"(6) + one 13-byte "/a" rule. */
#define RULE2  (NGX_CACHE_PURGE_STATE_HEADER + 6 + 11 + 2)

static void mutate_short(void) { image_len = 10; }
static void mutate_magic(void) { image[0] ^= 0xff; }
static void mutate_version(void) { image[4] = 3; }
static void mutate_ns_len(void) { image[8] = 7; }
static void mutate_ns_byte(void) { image[NGX_CACHE_PURGE_STATE_HEADER] = 'X'; }
static void mutate_reserved(void) { image[16] = 1; }
static void mutate_epoch(void) { image[24] = 'x'; }
static void mutate_baseline(void) { (void) ngx_http_cache_purge_put64(image + 40, 0); }
static void mutate_serial(void) { (void) ngx_http_cache_purge_put64(image + 48, 1); }
static void mutate_crc(void) { image[image_len - 1] ^= 0xff; }
static void mutate_trailing(void) { image_put("Z", 1); }
static void mutate_count_high(void) { image[12] = 0; image[13] = 0; image[14] = 9; }
static void mutate_count_low(void) { image[15] = 1; }
static void mutate_kind(void) { image[RULE2] = 2; }
static void mutate_key_len_zero(void) { image[RULE2 + 1] = 0; image[RULE2 + 2] = 0; }
static void mutate_generation_zero(void) { (void) ngx_http_cache_purge_put64(image + RULE2 + 3, 0); }
static void mutate_generation_over(void) { (void) ngx_http_cache_purge_put64(image + RULE2 + 3, 3); }
static void mutate_generation_base(void) { (void) ngx_http_cache_purge_put64(image + RULE2 + 3, 1); }

static void mutate_key_len_big(void)
{
    image[RULE2 + 1] = 0x20;
    image[RULE2 + 2] = 0x01;
}

static void mutate_truncated_rule(void) { image_len -= 3; }

static void mutate_truncated_key(void) { image_len -= 1; }

static void mutate_duplicate(void)
{
    /* Rebuild with two identical exact rules and reseal. */
    image_build(2, "0000000001", 1, 2, "images");
    image_rule(0, "/a", 2);
    image_rule(0, "/a", 2);
    image_fix_crc();
}

int main(void)
{
    ngx_http_cache_purge_snapshot_model_t  model;
    ngx_http_cache_purge_generation_t      state;
    ngx_slab_pool_t                        slab;
    const char                            *refusal;
    ngx_str_t                              key;
    ngx_int_t                              rc;
    unsigned                               logs, i;

    memset(&fixture_ns, 0, sizeof(fixture_ns));
    fixture_ns.name.len = 6;
    fixture_ns.name.data = (u_char *) "images";
    memset(&fixture_zone, 0, sizeof(fixture_zone));
    fixture_ns.zone = &fixture_zone;
    memset(&slab, 0, sizeof(slab));

    /* A fully valid image validates and yields the header fields. */
    build_valid();
    memset(&model, 0, sizeof(model));
    refusal = NULL;
    logs = fixture_log_count;
    rc = ngx_http_cache_purge_snapshot_validate(&fixture_ns, image, image_len,
                                                &model, &refusal);
    assert(rc == NGX_OK && refusal == NULL);
    assert(model.count == 2 && model.capacity >= 2 && model.entries != NULL);
    assert(model.baseline == 1 && model.serial == 2);
    assert(memcmp(model.epoch, "0000000001", 10) == 0);
    assert(fixture_log_count == logs);
    {
        unsigned  seen_exact = 0, seen_prefix = 0;
        for (i = 0; i < model.count; i++) {
            if (model.entries[i].kind == 0
                && model.entries[i].len == 2
                && memcmp(model.entries[i].key, "/a", 2) == 0
                && model.entries[i].generation == 2)
            {
                seen_exact = 1;
            }
            if (model.entries[i].kind == 1
                && model.entries[i].len == 1
                && memcmp(model.entries[i].key, "/", 1) == 0
                && model.entries[i].generation == 2)
            {
                seen_prefix = 1;
            }
        }
        assert(seen_exact && seen_prefix);
    }
    ngx_http_cache_purge_snapshot_model_free(&model, NULL);
    puts("valid snapshot validates into a complete temporary model");

    /* Every contract violation is refused and named, with the CRC32
     * recomputed wherever the corruption is not the checksum itself. */
    expect_refusal("short image refused",
                   "snapshot shorter than the format header",
                   mutate_short, 0);
    expect_refusal("bad magic refused", "bad snapshot magic", mutate_magic, 0);
    expect_refusal("bad version refused", "unsupported snapshot version",
                   mutate_version, 0);
    expect_refusal("namespace length refused",
                   "snapshot namespace length mismatch", mutate_ns_len, 0);
    expect_refusal("namespace identity refused",
                   "snapshot namespace identity mismatch", mutate_ns_byte, 0);
    expect_refusal("reserved header refused",
                   "snapshot reserved header fields are not zero",
                   mutate_reserved, 0);
    expect_refusal("epoch format refused",
                   "snapshot epoch is not ten decimal digits", mutate_epoch, 0);
    expect_refusal("zero baseline refused",
                   "snapshot generation counters are inconsistent",
                   mutate_baseline, 1);
    expect_refusal("serial below baseline refused",
                   "snapshot rule generation is outside the persisted range",
                   mutate_serial, 1);
    expect_refusal("count above the image refused",
                   "snapshot rule count exceeds the image",
                   mutate_count_high, 0);
    expect_refusal("unknown rule kind refused",
                   "snapshot rule kind is unknown", mutate_kind, 1);
    expect_refusal("zero key length refused",
                   "snapshot rule key length is out of range",
                   mutate_key_len_zero, 1);
    expect_refusal("oversized key refused",
                   "snapshot rule key length is out of range",
                   mutate_key_len_big, 1);
    expect_refusal("zero generation refused",
                   "snapshot rule generation is outside the persisted range",
                   mutate_generation_zero, 1);
    expect_refusal("generation above serial refused",
                   "snapshot rule generation is outside the persisted range",
                   mutate_generation_over, 1);
    expect_refusal("generation at baseline refused",
                   "snapshot rule generation is outside the persisted range",
                   mutate_generation_base, 1);
    expect_refusal("crc mismatch refused", "snapshot CRC32 mismatch",
                   mutate_crc, 0);
    expect_refusal("truncated rule refused", "snapshot rule is truncated",
                   mutate_truncated_rule, 1);
    expect_refusal("truncated key refused", "snapshot rule key is truncated",
                   mutate_truncated_key, 1);
    expect_refusal("extra rule refused", "snapshot has trailing bytes after its rules",
                   mutate_count_low, 1);
    expect_refusal("trailing byte refused",
                   "snapshot has trailing bytes after its rules",
                   mutate_trailing, 1);
    expect_refusal("duplicate rule refused", "snapshot has duplicate rules",
                   mutate_duplicate, 0);

    /* Boundaries that must stay valid: maximum key length and the exact
     * prefix/exact split of one selector. */
    image_build(2, "0000000001", 1, 2, "images");
    {
        u_char  long_key[NGX_CACHE_PURGE_LOGICAL_KEY_MAX];
        memset(long_key, 'x', sizeof(long_key));
        image_rule(0, "/a", 2);
        /* assemble the maximum-length rule by hand */
        {
            u_char  hdr[11];
            hdr[0] = 1;
            hdr[1] = (u_char) (sizeof(long_key) >> 8);
            hdr[2] = (u_char) sizeof(long_key);
            (void) ngx_http_cache_purge_put64(hdr + 3, 2);
            image_put(hdr, sizeof(hdr));
            image_put(long_key, sizeof(long_key));
        }
        image_fix_crc();
    }
    memset(&model, 0, sizeof(model));
    refusal = NULL;
    rc = ngx_http_cache_purge_snapshot_validate(&fixture_ns, image, image_len,
                                                &model, &refusal);
    assert(rc == NGX_OK && refusal == NULL && model.count == 2);
    ngx_http_cache_purge_snapshot_model_free(&model, NULL);
    puts("maximum key length and exact/prefix split stay valid");

    /* Model allocation failure is an honest error, not a refusal and not
     * a partial model: nothing validates, nothing is left allocated. */
    build_valid();
    fail_alloc = allocations + 1;
    memset(&model, 0xAA, sizeof(model));
    refusal = NULL;
    rc = ngx_http_cache_purge_snapshot_validate(&fixture_ns, image, image_len,
                                                &model, &refusal);
    assert(rc == NGX_ERROR && refusal == NULL);
    assert(model.entries == NULL && model.count == 0);
    /* A failure at the second growth (entries already live) still leaves
     * nothing behind: the grown-but-failed attempt frees the old model. */
    {
        unsigned rules;

        image_build(20, "0000000001", 1, 2, "images");
        for (rules = 0; rules < 20; rules++) {
            char key[8];
            snprintf(key, sizeof(key), "/%02u", rules);
            image_rule(0, key, 2);
        }
        image_fix_crc();
        fail_alloc = allocations + 2;  /* first growth lives, second fails */
        memset(&model, 0xAA, sizeof(model));
        refusal = NULL;
        rc = ngx_http_cache_purge_snapshot_validate(&fixture_ns, image,
                                                    image_len, &model,
                                                    &refusal);
        assert(rc == NGX_ERROR && refusal == NULL);
        assert(model.entries == NULL && model.count == 0);
        assert(live == 0);  /* no slab memory was ever touched */
        fail_alloc = 0;
        puts("second-growth allocation failure frees the partial model");
    }
    allocations = 0;
    puts("model allocation failure errors without a partial model");

    /* A validated model commits every rule to the shared state in one
     * step; a failed commit reports capacity and cleans the trie. */
    memset(&state, 0, sizeof(state));
    state.baseline = state.serial = 1;
    build_valid();
    memset(&model, 0, sizeof(model));
    refusal = NULL;
    rc = ngx_http_cache_purge_snapshot_validate(&fixture_ns, image, image_len,
                                                &model, &refusal);
    assert(rc == NGX_OK);
    {
        ngx_flag_t  too_large;

        rc = ngx_http_cache_purge_snapshot_commit(&slab, &model, &state,
                                                  &too_large);
        assert(rc == NGX_OK && !too_large);
        assert(state.baseline == 1 && state.serial == 2);
        assert(memcmp(state.epoch, "0000000001", 10) == 0);
        key.data = (u_char *) "/a";
        key.len = 2;
        assert(ngx_http_cache_purge_generation_lookup(&state, &key) == 2);
        key.data = (u_char *) "/anything";
        key.len = 9;
        assert(ngx_http_cache_purge_generation_lookup(&state, &key) == 2);
        key.data = (u_char *) "x";
        key.len = 1;
        assert(ngx_http_cache_purge_generation_lookup(&state, &key) == 1);
    }
    ngx_http_cache_purge_snapshot_model_free(&model, NULL);
    puts("a validated model commits every rule to shared state");

    /* Capacity failure during commit: capacity is reported and no
     * half-restored trie is left behind. */
    while (state.allocated != NULL || state.garbage != NULL) {
        ngx_http_cache_purge_rule_t  *node, **link;

        link = state.allocated != NULL ? &state.allocated : &state.garbage;
        node = *link;
        *link = node->allocated;
        ngx_shmtx_lock(&slab.mutex);
        ngx_slab_free_locked(&slab, node);
        ngx_shmtx_unlock(&slab.mutex);
    }
    memset(&state, 0, sizeof(state));
    state.baseline = state.serial = 1;
    build_valid();
    memset(&model, 0, sizeof(model));
    refusal = NULL;
    rc = ngx_http_cache_purge_snapshot_validate(&fixture_ns, image, image_len,
                                                &model, &refusal);
    assert(rc == NGX_OK);
    {
        ngx_flag_t  too_large;

        /* Both rules allocate nodes; fail the very first slab allocation. */
        fail_alloc = allocations + 1;
        rc = ngx_http_cache_purge_snapshot_commit(&slab, &model, &state,
                                                  &too_large);
        fail_alloc = 0;
        assert(rc == NGX_ERROR && too_large);
        assert(state.exact == NULL && state.prefix == NULL);
        assert(state.baseline == 1 && state.serial == 1);
        assert(state.allocated == NULL && state.tail == NULL);
    }
    ngx_http_cache_purge_snapshot_model_free(&model, NULL);
    while (state.garbage != NULL) {
        ngx_http_cache_purge_rule_t  *node;

        node = state.garbage;
        state.garbage = node->allocated;
        ngx_shmtx_lock(&slab.mutex);
        ngx_slab_free_locked(&slab, node);
        ngx_shmtx_unlock(&slab.mutex);
    }
    assert(live == 0);
    puts("commit capacity failure reports too_large and cleans the trie");

    puts("snapshot temporary-model validation checked");
    return 0;
}
