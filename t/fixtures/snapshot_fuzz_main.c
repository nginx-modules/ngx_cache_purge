/*
 * Seeded mutation fuzz for the restorable-snapshot validator. Built by
 * native_helpers.t: the shim, the types, the extracted production bodies and
 * the reference image assembly precede this file.
 *
 * Every case starts from a valid image, applies a few mutations and, most of
 * the time, reseals the CRC32, so that a corruption reaches the structural
 * checks instead of stopping at the checksum. A refused image must name one
 * reason, log it once and leave nothing behind. An accepted image must
 * produce a model that describes exactly the rules in the image and that
 * commits into a fresh generation state whose lookups agree with an
 * independent reference. The random sequence is fixed, so a failure names its
 * iteration and reproduces from it.
 */

#define FUZZ_SEED          0x9E3779B97F4A7C15ull
#define FUZZ_ITERATIONS    200000u
#define FUZZ_CAPACITY      65536u
#define FUZZ_SEEDS         5
#define FUZZ_MAX_RULES     8192
#define FUZZ_MAX_REASONS   32

/* More rules cannot fit into the capacity: eleven bytes is the smallest. */
typedef char fuzz_rules_fit[(FUZZ_MAX_RULES * 11 > FUZZ_CAPACITY) ? 1 : -1];

static u_char   fuzz_buf[FUZZ_CAPACITY];
static size_t   fuzz_len;
static unsigned fuzz_seed;
static uint64_t rng_state;

static u_char   seed_image[FUZZ_SEEDS][16384];
static size_t   seed_len[FUZZ_SEEDS];
static unsigned fuzz_iteration;

static struct {
    const char  *reason;
    unsigned    count;
} fuzz_reasons[FUZZ_MAX_REASONS];
static unsigned fuzz_reason_count;

static unsigned stat_accepted, stat_refused, stat_resealed, stat_repaired;
static unsigned stat_collisions;

static ngx_http_cache_purge_namespace_t  fuzz_ns;
static ngx_shm_zone_t                    fuzz_zone;

#define FUZZ_CHECK(cond, what)                                               \
    do {                                                                    \
        if (!(cond)) {                                                      \
            fprintf(stderr, "fuzz iteration %u: %s\n", fuzz_iteration,     \
                    what);                                                  \
            assert(0);                                                      \
        }                                                                   \
    } while (0)

static uint64_t
rng_next(void)
{
    uint64_t  x;

    x = rng_state;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    rng_state = x;
    return x * 0x2545F4914F6CDD1Dull;
}

static uint32_t
rng_below(uint32_t bound)
{
    return (uint32_t) (rng_next() % bound);
}

static size_t
size_min(size_t a, size_t b)
{
    return a < b ? a : b;
}

static uint32_t
pick32(void)
{
    static const uint32_t  values[6] = {
        0, 1, 2, 0x7fffffffu, 0x80000000u, 0xffffffffu
    };

    return rng_below(2) ? (uint32_t) rng_next() : values[rng_below(6)];
}

static uint64_t
pick64(void)
{
    static const uint64_t  values[5] = {
        0, 1, 2, 0x7fffffffffffffffull, 0xffffffffffffffffull
    };

    return rng_below(2) ? rng_next() : values[rng_below(5)];
}

/* --- seeds --------------------------------------------------------------- */

static void
seed_store(unsigned index)
{
    assert(image_len <= sizeof(seed_image[0]));
    memcpy(seed_image[index], image, image_len);
    seed_len[index] = image_len;
}

static void
seeds_build(void)
{
    unsigned  i;
    char      key[8];

    /* The canonical two-rule image. */
    build_valid();
    seed_store(0);

    /* Twenty exact rules. */
    image_build(20, "0000000001", 1, 2, "images");
    for (i = 0; i < 20; i++) {
        snprintf(key, sizeof(key), "/%02u", i);
        image_rule(0, key, 2);
    }
    image_fix_crc();
    seed_store(1);

    /* One short exact rule and one long exact rule. */
    image_build(2, "0000000001", 1, 2, "images");
    image_rule(0, "/a", 2);
    {
        u_char  long_key[2048];
        u_char  hdr[11];

        memset(long_key, 'x', sizeof(long_key));
        hdr[0] = 1;
        hdr[1] = (u_char) (sizeof(long_key) >> 8);
        hdr[2] = (u_char) sizeof(long_key);
        (void) ngx_http_cache_purge_put64(hdr + 3, 2);
        image_put(hdr, sizeof(hdr));
        image_put(long_key, sizeof(long_key));
    }
    image_fix_crc();
    seed_store(2);

    /* A raised baseline, prefix and exact rules, upper and lower case. */
    image_build(6, "1234567890", 5, 11, "images");
    image_rule(1, "/UP", 6);
    image_rule(0, "/a/b/c", 7);
    image_rule(0, "/mixed/Case", 10);
    image_rule(1, "x", 11);
    image_rule(0, "/mixed/case", 8);
    image_rule(0, "/z", 9);
    image_fix_crc();
    seed_store(3);

    /* One prefix rule at the only legal generation. */
    image_build(1, "0000000001", 1, 1, "images");
    image_rule(1, "/", 1);
    image_fix_crc();
    seed_store(4);
}

/* --- mutations ----------------------------------------------------------- */

static void
mutate(void)
{
    uint32_t  op, n, i, block, from, to, other;
    u_char    swap;

    op = rng_below(11);

    switch (op) {
    case 0:  /* bit flip */
        if (fuzz_len > 0) {
            fuzz_buf[rng_below((uint32_t) fuzz_len)] ^=
                (u_char) (1u << rng_below(8));
        }
        break;

    case 1: {  /* an interesting byte */
        static const u_char  values[7] = {
            0x00, 0x01, 0x2f, 0x30, 0x39, 0x7f, 0xff
        };

        if (fuzz_len > 0) {
            fuzz_buf[rng_below((uint32_t) fuzz_len)] = values[rng_below(7)];
        }
        break;
    }

    case 2:  /* a 32-bit field */
        if (fuzz_len >= 4) {
            to = rng_below((uint32_t) (fuzz_len - 3));
            (void) ngx_http_cache_purge_put32(fuzz_buf + to, pick32());
        }
        break;

    case 3:  /* a 64-bit field */
        if (fuzz_len >= 8) {
            to = rng_below((uint32_t) (fuzz_len - 7));
            (void) ngx_http_cache_purge_put64(fuzz_buf + to, pick64());
        }
        break;

    case 4:  /* copy a block elsewhere in the image */
        if (fuzz_len >= 2) {
            block = 1 + rng_below((uint32_t) size_min(fuzz_len, 256));
            from = rng_below((uint32_t) (fuzz_len - block + 1));
            to = rng_below((uint32_t) (fuzz_len - block + 1));
            memmove(fuzz_buf + to, fuzz_buf + from, block);
        }
        break;

    case 5:  /* truncate */
        if (fuzz_len > 0) {
            fuzz_len = rng_below((uint32_t) fuzz_len);
        }
        break;

    case 6:  /* extend with random bytes */
        n = 1 + rng_below(64);
        if (fuzz_len + n <= FUZZ_CAPACITY) {
            for (i = 0; i < n; i++) {
                fuzz_buf[fuzz_len + i] = (u_char) rng_next();
            }
            fuzz_len += n;
        }
        break;

    case 7:  /* reverse a block */
        if (fuzz_len >= 2) {
            block = 2 + rng_below((uint32_t) (size_min(fuzz_len, 64) - 1));
            from = rng_below((uint32_t) (fuzz_len - block + 1));
            for (i = 0; i < block / 2; i++) {
                swap = fuzz_buf[from + i];
                fuzz_buf[from + i] = fuzz_buf[from + block - 1 - i];
                fuzz_buf[from + block - 1 - i] = swap;
            }
        }
        break;

    case 8:  /* swap two bytes */
        if (fuzz_len >= 2) {
            from = rng_below((uint32_t) fuzz_len);
            to = rng_below((uint32_t) fuzz_len);
            swap = fuzz_buf[from];
            fuzz_buf[from] = fuzz_buf[to];
            fuzz_buf[to] = swap;
        }
        break;

    case 9:  /* splice bytes from another seed image */
        other = rng_below(FUZZ_SEEDS - 1);
        if (other >= fuzz_seed) {
            other++;
        }
        if (fuzz_len > 0 && seed_len[other] > 0) {
            block = 1 + rng_below((uint32_t) size_min(seed_len[other], 64));
            from = rng_below((uint32_t) (seed_len[other] - block + 1));
            to = rng_below((uint32_t) fuzz_len);
            memcpy(fuzz_buf + to, seed_image[other] + from,
                   size_min(block, fuzz_len - to));
        }
        break;

    default:  /* duplicate a block onto the bytes after it */
        if (fuzz_len >= 2) {
            block = 1 + rng_below((uint32_t) size_min(fuzz_len, 128));
            from = rng_below((uint32_t) (fuzz_len - block + 1));
            to = (uint32_t) size_min(from + block, fuzz_len - block);
            memmove(fuzz_buf + to, fuzz_buf + from, block);
        }
        break;
    }
}

/*
 * Make the rule table self-consistent after a mutation: count the rules that
 * still parse from the end of the namespace name. Accepted images then
 * differ from their seed in the rules themselves, not only in a stale count.
 */
static void
repair_rules(void)
{
    size_t    p, end, rules;
    uint32_t  ns_len, key_len;

    if (fuzz_len < NGX_CACHE_PURGE_STATE_HEADER + 1) {
        return;
    }

    ns_len = ngx_http_cache_purge_get32(fuzz_buf + 8);
    if (ns_len != fuzz_ns.name.len) {
        return;
    }

    p = NGX_CACHE_PURGE_STATE_HEADER + ns_len;
    end = fuzz_len;
    rules = 0;

    for ( ;; ) {
        if (end - p < 11 || fuzz_buf[p] > 1) {
            break;
        }
        key_len = ((uint32_t) fuzz_buf[p + 1] << 8) | fuzz_buf[p + 2];
        if (key_len == 0 || key_len > NGX_CACHE_PURGE_LOGICAL_KEY_MAX
            || end - p < 11 + key_len)
        {
            break;
        }
        p += 11 + key_len;
        rules++;
    }

    if (rng_below(2)) {
        fuzz_len = p;  /* drop whatever follows the last parseable rule */
    }
    (void) ngx_http_cache_purge_put32(fuzz_buf + 12, (uint32_t) rules);
}

static void
reseal_crc(void)
{
    uint32_t  crc;

    if (fuzz_len < NGX_CACHE_PURGE_STATE_CRC + 4) {
        return;
    }

    memset(fuzz_buf + NGX_CACHE_PURGE_STATE_CRC, 0, 4);
    crc = 0xffffffffu;
    crc = fixture_crc_step(crc, fuzz_buf, fuzz_len);
    crc ^= 0xffffffffu;
    (void) ngx_http_cache_purge_put32(fuzz_buf + NGX_CACHE_PURGE_STATE_CRC, crc);
}

/* --- the oracle ---------------------------------------------------------- */

/* The rules of the image, read straight from the bytes, to be matched with
 * the entries of an accepted model one for one. */
static struct {
    u_char     kind;
    uint32_t   len;
    uint64_t   generation;
    const u_char  *key;
    int        taken;
} fuzz_rules[FUZZ_MAX_RULES];
static unsigned fuzz_rule_count;

static void
image_rules_scan(void)
{
    size_t    p;
    uint32_t  ns_len, key_len;

    fuzz_rule_count = 0;
    if (fuzz_len < NGX_CACHE_PURGE_STATE_HEADER + 1) {
        return;
    }
    ns_len = ngx_http_cache_purge_get32(fuzz_buf + 8);
    if (ns_len > fuzz_len) {
        return;
    }
    p = NGX_CACHE_PURGE_STATE_HEADER + ns_len;

    while (fuzz_len - p >= 11 && fuzz_buf[p] <= 1) {
        key_len = ((uint32_t) fuzz_buf[p + 1] << 8) | fuzz_buf[p + 2];
        if (key_len == 0 || key_len > NGX_CACHE_PURGE_LOGICAL_KEY_MAX
            || fuzz_len - p < 11 + key_len)
        {
            break;
        }
        assert(fuzz_rule_count < FUZZ_MAX_RULES);
        fuzz_rules[fuzz_rule_count].kind = fuzz_buf[p];
        fuzz_rules[fuzz_rule_count].len = key_len;
        fuzz_rules[fuzz_rule_count].generation =
            ngx_http_cache_purge_get64(fuzz_buf + p + 3);
        fuzz_rules[fuzz_rule_count].key = fuzz_buf + p + 11;
        fuzz_rules[fuzz_rule_count].taken = 0;
        fuzz_rule_count++;
        p += 11 + key_len;
    }
}

static int
image_rules_take(const ngx_http_cache_purge_snapshot_entry_t *entry)
{
    unsigned  i;

    for (i = 0; i < fuzz_rule_count; i++) {
        if (!fuzz_rules[i].taken
            && fuzz_rules[i].kind == entry->kind
            && fuzz_rules[i].len == entry->len
            && fuzz_rules[i].generation == entry->generation
            && ngx_memcmp(fuzz_rules[i].key, entry->key, entry->len) == 0)
        {
            fuzz_rules[i].taken = 1;
            return 1;
        }
    }
    return 0;
}

static int
image_rules_all_taken(void)
{
    unsigned  i;

    for (i = 0; i < fuzz_rule_count; i++) {
        if (!fuzz_rules[i].taken) {
            return 0;
        }
    }
    return 1;
}

/*
 * Prefix rules are matched without regard to letter case, so two prefix rules
 * that differ only in case share one trie node and the later one wins. The
 * writer never emits such a pair. When a mutant contains one, the lookups
 * are only checked for their range.
 */
static int
model_has_case_collision(const ngx_http_cache_purge_snapshot_model_t *model)
{
    unsigned  i, j, k;

    for (i = 0; i < model->count; i++) {
        if (model->entries[i].kind != 1) {
            continue;
        }
        for (j = i + 1; j < model->count; j++) {
            if (model->entries[j].kind != 1
                || model->entries[j].len != model->entries[i].len)
            {
                continue;
            }
            for (k = 0; k < model->entries[i].len; k++) {
                if (ngx_tolower(model->entries[i].key[k])
                    != ngx_tolower(model->entries[j].key[k]))
                {
                    break;
                }
            }
            if (k == model->entries[i].len) {
                return 1;
            }
        }
    }
    return 0;
}

/* The lookup contract in plain terms: the highest generation among the
 * rules that match the key, exact or as a case-insensitive prefix. */
static uint64_t
reference_lookup(const ngx_http_cache_purge_snapshot_model_t *model,
    const u_char *key, size_t key_len)
{
    const ngx_http_cache_purge_snapshot_entry_t  *e;
    uint64_t                                       generation;
    unsigned                                       i, k;

    generation = model->baseline;
    for (i = 0; i < model->count; i++) {
        e = &model->entries[i];
        if (e->kind == 0) {
            if (e->len != key_len || ngx_memcmp(e->key, key, key_len) != 0) {
                continue;
            }
        } else {
            if (e->len > key_len) {
                continue;
            }
            for (k = 0; k < e->len; k++) {
                if (ngx_tolower(e->key[k]) != ngx_tolower(key[k])) {
                    break;
                }
            }
            if (k != e->len) {
                continue;
            }
        }
        if (e->generation > generation) {
            generation = e->generation;
        }
    }
    return generation;
}

static void
state_free(ngx_slab_pool_t *slab, ngx_http_cache_purge_generation_t *state)
{
    ngx_http_cache_purge_rule_t  *node, **link;

    while (state->allocated != NULL || state->garbage != NULL) {
        link = state->allocated != NULL ? &state->allocated : &state->garbage;
        node = *link;
        *link = node->allocated;
        ngx_shmtx_lock(&slab->mutex);
        ngx_slab_free_locked(slab, node);
        ngx_shmtx_unlock(&slab->mutex);
    }
}

static void
reason_record(const char *reason)
{
    unsigned  i;

    for (i = 0; i < fuzz_reason_count; i++) {
        if (strcmp(fuzz_reasons[i].reason, reason) == 0) {
            fuzz_reasons[i].count++;
            return;
        }
    }
    if (fuzz_reason_count < FUZZ_MAX_REASONS) {
        fuzz_reasons[fuzz_reason_count].reason = reason;
        fuzz_reasons[fuzz_reason_count].count = 1;
        fuzz_reason_count++;
    }
}

/*
 * One case: whatever is in fuzz_buf. This is the entry point a
 * coverage-guided fuzzer would call with its own input.
 */
static void
snapshot_fuzz_one(ngx_slab_pool_t *slab)
{
    ngx_http_cache_purge_snapshot_model_t     model;
    ngx_http_cache_purge_generation_t         state;
    const ngx_http_cache_purge_snapshot_entry_t  *e;
    static u_char                             probe[NGX_CACHE_PURGE_LOGICAL_KEY_MAX + 1];
    const char                               *refusal;
    ngx_flag_t                                too_large;
    ngx_str_t                                 key;
    uint64_t                                  generation;
    unsigned                                  logs, i, k, used, collisions;
    int                                       free_byte;
    ngx_int_t                                 rc;

    logs = fixture_log_count;
    refusal = (const char *) 1;  /* the validator clears it first thing */
    memset(&model, 0xAA, sizeof(model));

    rc = ngx_http_cache_purge_snapshot_validate(&fuzz_ns, fuzz_buf, fuzz_len,
                                                &model, &refusal);

    if (rc == NGX_DECLINED) {
        FUZZ_CHECK(refusal != NULL, "a refusal names no reason");
        FUZZ_CHECK(model.count == 0 && model.entries == NULL,
                   "a refusal leaves a partial model behind");
        FUZZ_CHECK(fixture_log_count == logs + 1,
                   "a refusal is not logged exactly once");
        stat_refused++;
        reason_record(refusal);
        return;
    }

    FUZZ_CHECK(rc == NGX_OK,
               "the validator returned an error without an allocation failure");
    FUZZ_CHECK(refusal == NULL, "an accepted image carries a refusal");
    FUZZ_CHECK(fixture_log_count == logs, "an accepted image was logged");

    /* The model describes the image, rule for rule. */
    FUZZ_CHECK(model.count == ngx_http_cache_purge_get32(fuzz_buf + 12),
               "model count differs from the header");
    FUZZ_CHECK(model.baseline == ngx_http_cache_purge_get64(fuzz_buf + 40)
               && model.serial == ngx_http_cache_purge_get64(fuzz_buf + 48),
               "model counters differ from the header");
    FUZZ_CHECK(ngx_memcmp(model.epoch, fuzz_buf + 24, 10) == 0,
               "model epoch differs from the header");
    FUZZ_CHECK(model.entries != NULL || model.count == 0,
               "an empty model owns entries");
    image_rules_scan();
    FUZZ_CHECK(fuzz_rule_count == model.count,
               "the image rules do not parse back to the model count");
    for (i = 0; i < model.count; i++) {
        e = &model.entries[i];
        FUZZ_CHECK(e->kind <= 1, "unknown kind in the model");
        FUZZ_CHECK(e->len >= 1 && e->len <= NGX_CACHE_PURGE_LOGICAL_KEY_MAX,
                   "key length out of range in the model");
        FUZZ_CHECK(e->key >= fuzz_buf && e->key + e->len <= fuzz_buf + fuzz_len,
                   "a model key points outside the image");
        FUZZ_CHECK(e->generation > model.baseline && e->generation <= model.serial,
                   "rule generation outside the persisted range in the model");
        FUZZ_CHECK(image_rules_take(e), "a model entry is not a rule of the image");
    }
    FUZZ_CHECK(image_rules_all_taken(), "a rule of the image is missing from the model");
    collisions = model_has_case_collision(&model);

    /* The model commits, and the tries answer like the reference. */
    memset(&state, 0, sizeof(state));
    too_large = 0;
    rc = ngx_http_cache_purge_snapshot_commit(slab, &model, &state,
                                               &too_large);
    FUZZ_CHECK(rc == NGX_OK && !too_large, "an accepted model failed to commit");
    FUZZ_CHECK(state.baseline == model.baseline && state.serial == model.serial
               && ngx_memcmp(state.epoch, model.epoch, 10) == 0,
               "committed counters differ from the model");

    for (i = 0; i < model.count; i++) {
        e = &model.entries[i];

        /* The rule's own key. */
        key.data = e->key;
        key.len = e->len;
        generation = ngx_http_cache_purge_generation_lookup(&state, &key);
        if (collisions) {
            FUZZ_CHECK(generation >= model.baseline && generation <= model.serial,
                       "lookup left the persisted range");
        } else {
            FUZZ_CHECK(generation == reference_lookup(&model, e->key, e->len),
                       "lookup of a rule key disagrees with the reference");
        }

        /* The same key one byte longer: exact rules stop matching here. */
        if (e->len < NGX_CACHE_PURGE_LOGICAL_KEY_MAX) {
            ngx_memcpy(probe, e->key, e->len);
            probe[e->len] = (u_char) ('0' + (i % 10));
            key.data = probe;
            key.len = e->len + 1;
            generation = ngx_http_cache_purge_generation_lookup(&state, &key);
            if (collisions) {
                FUZZ_CHECK(generation >= model.baseline && generation <= model.serial,
                           "lookup left the persisted range");
            } else {
                FUZZ_CHECK(generation == reference_lookup(&model, probe, e->len + 1),
                           "lookup of an extended key disagrees with the reference");
            }
        }
    }

    /* A key that starts with a byte no rule starts with gets the baseline,
     * unless a prefix rule still matches it later on, which the reference
     * knows too. */
    free_byte = -1;
    for (k = 1; k < 256 && free_byte < 0; k++) {
        used = 0;
        for (i = 0; i < model.count; i++) {
            e = &model.entries[i];
            if ((e->kind == 0 ? e->key[0] : ngx_tolower(e->key[0]))
                == (e->kind == 0 ? k : ngx_tolower((u_char) k)))
            {
                used = 1;
            }
        }
        if (!used) {
            free_byte = (int) k;
        }
    }
    if (free_byte >= 0 && !collisions) {
        probe[0] = (u_char) free_byte;
        probe[1] = '/';
        probe[2] = 'q';
        key.data = probe;
        key.len = 3;
        generation = ngx_http_cache_purge_generation_lookup(&state, &key);
        FUZZ_CHECK(generation == reference_lookup(&model, probe, 3),
                   "lookup of a fresh key disagrees with the reference");
    }

    if (collisions) {
        stat_collisions++;
    }
    state_free(slab, &state);
    FUZZ_CHECK(live == 0, "the commit left slab memory behind");
    ngx_http_cache_purge_snapshot_model_free(&model, NULL);
    stat_accepted++;
}

int main(void)
{
    ngx_slab_pool_t  slab;
    unsigned         i, mutations, reasons;

    memset(&fuzz_ns, 0, sizeof(fuzz_ns));
    fuzz_ns.name.len = 6;
    fuzz_ns.name.data = (u_char *) "images";
    memset(&fuzz_zone, 0, sizeof(fuzz_zone));
    fuzz_ns.zone = &fuzz_zone;
    memset(&slab, 0, sizeof(slab));

    seeds_build();

    rng_state = FUZZ_SEED;
    for (fuzz_iteration = 0; fuzz_iteration < FUZZ_ITERATIONS;
         fuzz_iteration++)
    {
        fuzz_seed = rng_below(FUZZ_SEEDS);
        assert(seed_len[fuzz_seed] <= FUZZ_CAPACITY);
        memcpy(fuzz_buf, seed_image[fuzz_seed], seed_len[fuzz_seed]);
        fuzz_len = seed_len[fuzz_seed];

        mutations = 1 + rng_below(3);
        for (i = 0; i < mutations; i++) {
            mutate();
        }
        if (rng_below(3) == 0) {
            repair_rules();
            stat_repaired++;
        }
        if (rng_below(4) != 0) {
            reseal_crc();
            stat_resealed++;
        }

        snapshot_fuzz_one(&slab);
    }

    assert(live == 0 && !locked);

    reasons = 0;
    for (i = 0; i < fuzz_reason_count; i++) {
        if (fuzz_reasons[i].count) {
            reasons++;
        }
    }

    printf("snapshot fuzz: %u mutants, %u accepted, %u refused, "
           "%u resealed, %u repaired, %u with case-colliding prefix rules\n",
           FUZZ_ITERATIONS, stat_accepted, stat_refused, stat_resealed,
           stat_repaired, stat_collisions);
    for (i = 0; i < fuzz_reason_count; i++) {
        printf("  %7u  %s\n", fuzz_reasons[i].count, fuzz_reasons[i].reason);
    }

    /*
     * The loop only proves something when it reaches both sides of the
     * validator and every refusal a 64 KiB image can provoke. The numbers are
     * fixed by the seed, so a mutator change that lost that coverage would
     * show here. The thresholds sit well below what the seed produces.
     */
    FUZZ_CHECK(stat_accepted > FUZZ_ITERATIONS / 20, "too few mutants were accepted");
    FUZZ_CHECK(stat_refused > FUZZ_ITERATIONS / 4, "too few mutants were refused");
    FUZZ_CHECK(stat_resealed > FUZZ_ITERATIONS / 2, "too few mutants were resealed");
    FUZZ_CHECK(reasons >= 15, "too few distinct refusals were reached");

    puts("snapshot validator survived the seeded mutation fuzz");
    return 0;
}
