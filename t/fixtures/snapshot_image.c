/*
 * Reference image assembly for the snapshot validator fixtures: the
 * committed format is header, namespace name, rules, CRC32. Placed after the
 * shim, the types and the extracted production bodies.
 */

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

/* The writer's checksum over an image: the CRC field counts as four zero
 * bytes while it is computed. */
static void
image_seal_crc(u_char *buf, size_t len)
{
    uint32_t crc;

    memset(buf + NGX_CACHE_PURGE_STATE_CRC, 0, 4);
    crc = 0xffffffffu;
    crc = fixture_crc_step(crc, buf, len);
    crc ^= 0xffffffffu;
    (void) ngx_http_cache_purge_put32(buf + NGX_CACHE_PURGE_STATE_CRC, crc);
}

static void
image_fix_crc(void)
{
    image_seal_crc(image, image_len);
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
