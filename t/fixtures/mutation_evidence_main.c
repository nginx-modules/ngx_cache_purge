#include <assert.h>
#include <stdio.h>
#include <string.h>

static void
set_state(ngx_http_cache_purge_generation_t *state, uint64_t serial,
    uint64_t committed, int in_progress, int poisoned)
{
    memset(state, 0, sizeof(*state));
    state->serial = serial;
    state->committed_serial = committed;
    state->mutation_in_progress = in_progress;
    state->poisoned = poisoned;
}

int
main(void)
{
    ngx_http_cache_purge_generation_t  state;

    /* The extracted types block carries this boot flag; the fixture never
     * boots a namespace, so it stays unset. */
    assert(ngx_cache_purge_state_booted == 0);

    /* Every accepted mutation committed: snapshots may publish clean. */
    set_state(&state, 5, 5, 0, 0);
    assert(!ngx_http_cache_purge_generation_evidence_refused(&state));

    /* A live mutation between its durable steps blocks the snapshot. */
    set_state(&state, 5, 4, 1, 0);
    assert(ngx_http_cache_purge_generation_evidence_refused(&state));

    /* Committed evidence lagging the serial blocks too: a mutator died
     * between the serial increment and the commit record. */
    set_state(&state, 5, 4, 0, 0);
    assert(ngx_http_cache_purge_generation_evidence_refused(&state));

    /* Poisoned is sticky for the whole run once latched. */
    set_state(&state, 5, 5, 0, 1);
    assert(ngx_http_cache_purge_generation_evidence_refused(&state));

    /* A fresh boot starts clean. */
    set_state(&state, 1, 1, 0, 0);
    assert(!ngx_http_cache_purge_generation_evidence_refused(&state));

    fprintf(stderr, "evidence gate matrix ok\n");
    return 0;
}
