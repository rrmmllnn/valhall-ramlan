// PEANUTS: deferred inline uniform buffer updates (coalescing, overlap test, and CPU shadow apply), pure C with no Vulkan dependency.
// Used by dm/gfx/vk_android/vka_draw.c (vka_rp_ub_defer, ub_overlaps, ub_apply) and checked by dm/host/tests/t_android_ubdefer.c.
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum { VKA_UB_MAX = 256 };

typedef struct {
    uint64_t dst, n, cap;
    uint8_t *data;
} vka_ub_ent;

// PEANUTS: deferred uniform updates keep several shadows (vka_ub_defer.h)
// Shadows already built for a uniform buffer binding (vka_draw.c ubo_desc keeps the scratch span of memo slot i in its own array): a slot stays good while no changed update
// since it was made touched its range (the update log) and no other write to guest memory was recorded (the caller's `other` count)
enum { VKA_UBM_N = 256, VKA_UBM_BUCKETS = 512, VKA_UBL_N = 512 };   // ramlan.35: 64 round-robin slots thrashed when a pass binds >64 distinct (addr,size) shadows; retention costs no new memory (scratch already in the submission arena)
typedef struct {
    int n;
    uint64_t lo, hi, pmask;
    // PEANUTS: deferred uniform updates keep several shadows (vka_ub_defer.h)
    uint64_t seq;                                         // changed updates so far (never reset): the update log's clock
    struct { uint64_t lo, hi; } log[VKA_UBL_N];           // update number s (1 based) is log[s % VKA_UBL_N]
    struct { uint64_t addr, size, seq, other, tick; int valid, clean; } m[VKA_UBM_N];   // PEANUTS: clean: the shadow was read with every pending write known (vka_ub_memo_prev); ramlan.35: tick = last access (LRU eviction)
    int m_next; uint64_t m_tick;   // ramlan.35: LRU clock
    uint8_t m_head[VKA_UBM_BUCKETS], m_link[VKA_UBM_N], m_bkt[VKA_UBM_N];
    vka_ub_ent e[VKA_UB_MAX];
} vka_ub_q;

static inline uint64_t vka_ub_pmask(uint64_t lo, uint64_t hi) {
    if (hi <= lo) return 0;
    if (hi - lo >= (64ull << 12)) return ~0ull;
    uint64_t p0 = lo >> 12, p1 = (hi - 1) >> 12, m = 0;
    for (uint64_t p = p0; p <= p1; p++) m |= 1ull << (p & 63);
    return m;
}

static inline uint8_t vka_ub_mbkt(uint64_t addr, uint64_t size) {
    uint32_t h = (uint32_t)((addr >> 4) ^ (addr >> 13) ^ (size >> 4));
    return (uint8_t)(((h * 2654435761u) >> 25) & (VKA_UBM_BUCKETS - 1));
}

// PEANUTS: deferred uniform updates keep several shadows (vka_ub_defer.h)
static inline void vka_ub_memo_clear(vka_ub_q *q) {
    for (int i = 0; i < VKA_UBM_N; i++) q->m[i].valid = 0;
    memset(q->m_head, 0, sizeof q->m_head);
    memset(q->m_link, 0, sizeof q->m_link);
}

static inline void vka_ub_reset(vka_ub_q *q) {
    q->n = 0;
    q->lo = 0;
    q->hi = 0;
    q->pmask = 0;
    // PEANUTS: deferred uniform updates keep several shadows (vka_ub_defer.h)
    vka_ub_memo_clear(q);
}

// Did a changed update after number `since` touch [addr, addr + size)? (Too many since to look at: yes.)
static inline int vka_ub_touched_since(const vka_ub_q *q, uint64_t since, uint64_t addr, uint64_t size) {
    if (q->seq - since > VKA_UBL_N) return 1;
    uint64_t b = size <= UINT64_MAX - addr ? addr + size : UINT64_MAX;
    for (uint64_t s = since + 1; s <= q->seq; s++) {
        if (q->log[s % VKA_UBL_N].lo < b && addr < q->log[s % VKA_UBL_N].hi) return 1;
    }
    return 0;
}

// The memo slot holding the shadow of exactly [addr, addr + size) that is still current, or -1
static inline int vka_ub_memo_find(vka_ub_q *q, uint64_t addr, uint64_t size, uint64_t other) {
    for (uint8_t e = q->m_head[vka_ub_mbkt(addr, size)]; e; e = q->m_link[e - 1]) {
        int i = (int)e - 1;
        if (q->m[i].valid && q->m[i].addr == addr && q->m[i].size == size && q->m[i].other == other && !vka_ub_touched_since(q, q->m[i].seq, addr, size)) {
            q->m[i].seq = q->seq;
            q->m[i].tick = ++q->m_tick;   // ramlan.35: a hit makes the slot hot (was: blind round-robin evicted hot slots)
            return i;
        }
    }
    return -1;
}

// A slot for a shadow made now (the oldest one's), already marked current
static inline int vka_ub_memo_put(vka_ub_q *q, uint64_t addr, uint64_t size, uint64_t other) {
    // ramlan.35: evict the least recently used slot (scan only on put; cheap next to the shadow memcpy it protects). m_next kept as the tie-break start.
    int i = q->m_next;
    for (int k = 0; k < VKA_UBM_N; k++) { int j = (q->m_next + k) % VKA_UBM_N; if (!q->m[j].valid) { i = j; break; } if (q->m[j].tick < q->m[i].tick) i = j; }
    q->m_next = (i + 1) % VKA_UBM_N;
    if (q->m[i].valid) {
        uint8_t *pp = &q->m_head[q->m_bkt[i]];
        uint8_t tag = (uint8_t)(i + 1);
        while (*pp && *pp != tag) pp = &q->m_link[*pp - 1];
        if (*pp == tag) *pp = q->m_link[i];
    }
    uint8_t b = vka_ub_mbkt(addr, size);
    q->m[i].addr = addr; q->m[i].size = size; q->m[i].seq = q->seq; q->m[i].other = other; q->m[i].valid = 1; q->m[i].clean = 0; q->m[i].tick = ++q->m_tick;   // ramlan.35
    q->m_bkt[i] = b;
    q->m_link[i] = q->m_head[b];
    q->m_head[b] = (uint8_t)(i + 1);
    return i;
}

// PEANUTS: incremental shadows (vka_draw.c ubo_desc, DM_VK_UB_INC). The newest clean slot of exactly [addr, addr + size) made with this `other` count, whether or not an
// update touched its range since, or -1. Its shadow plus the queue's updates over the range (vka_ub_apply) is the range as the GPU will see it now: since it was made no
// other write was recorded, and every update since is in the queue, which holds each updated byte's newest value (the same assumption the memo makes: the CPU does not
// write a range that inline updates are deferred over while the pass is open). A clean slot also says the range has no pending opaque write or copy over it (ub_hazard)
// (Valhall's bucket-chain memo kept; Peanuts searches its hashed slots instead)
static inline int vka_ub_memo_prev(const vka_ub_q *q, uint64_t addr, uint64_t size, uint64_t other) {
    int best = -1;
    for (uint8_t e = q->m_head[vka_ub_mbkt(addr, size)]; e; e = q->m_link[e - 1]) {
        int i = (int)e - 1;
        if (!q->m[i].valid || !q->m[i].clean || q->m[i].addr != addr || q->m[i].size != size || q->m[i].other != other) continue;
        if (best < 0 || q->m[i].seq > q->m[best].seq) best = i;
    }
    return best;
}

static inline void vka_ub_free(vka_ub_q *q) {
    for (int i = 0; i < VKA_UB_MAX; i++) free(q->e[i].data);
    memset(q, 0, sizeof *q);
}

static inline int vka_ub_overlaps(const vka_ub_q *q, uint64_t addr, uint64_t size) {
    uint64_t b = size <= UINT64_MAX - addr ? addr + size : UINT64_MAX;   // PEANUTS: bounded draw ranges
    if (!q->n || !size || b <= q->lo || addr >= q->hi) return 0;
    if (!(q->pmask & vka_ub_pmask(addr, b))) return 0;
    for (int i = 0; i < q->n; i++) {
        if (q->e[i].dst < b && addr < q->e[i].dst + q->e[i].n) return 1;
    }
    return 0;
}

static inline void vka_ub_apply(const vka_ub_q *q, uint64_t addr, void *out, size_t size) {
    uint64_t b = size <= UINT64_MAX - addr ? addr + (uint64_t)size : UINT64_MAX;
    if (!q->n || !size || b <= q->lo || addr >= q->hi) return;
    uint8_t *c = (uint8_t *)out;
    for (int i = 0; i < q->n; i++) {
        uint64_t lo = q->e[i].dst > addr ? q->e[i].dst : addr;
        uint64_t hi = q->e[i].dst + q->e[i].n < b ? q->e[i].dst + q->e[i].n : b;
        if (lo < hi) memcpy(c + (lo - addr), q->e[i].data + (lo - q->e[i].dst), (size_t)(hi - lo));
    }
}

// Coalesce an inline update [dst, dst + n) into q, preserving write order.
// Returns 1 if kept (setting *changed = 1 if bytes or bounds changed, 0 if an identical repeat was skipped), 0 if q is full or allocation failed.
static inline int vka_ub_defer(vka_ub_q *q, uint64_t dst, uint64_t n, const void *data, int *changed) {
    if (changed) *changed = 0;
    if (!n || dst > UINT64_MAX - n) return 0;
    uint64_t end = dst + n;
    int slot = -1;
    for (int i = q->n - 1; i >= 0; i--) {
        uint64_t lo = q->e[i].dst, hi = lo + q->e[i].n;
        if (lo <= dst && end <= hi) {
            if (!memcmp(q->e[i].data + (dst - lo), data, (size_t)n)) return 1;
            slot = i;
            break;
        }
        if (lo <= end && dst <= hi) {
            slot = i;
            break;
        }
    }
    if (slot >= 0) {
        uint64_t lo = q->e[slot].dst, hi = lo + q->e[slot].n;
        uint64_t new_lo = dst < lo ? dst : lo, new_hi = end > hi ? end : hi;
        uint64_t need = new_hi - new_lo;
        if (need > q->e[slot].cap) {
            uint64_t nc = need < 256 ? 256 : need * 2;
            uint8_t *p = (uint8_t *)realloc(q->e[slot].data, (size_t)nc);
            if (!p) return 0;
            q->e[slot].data = p;
            q->e[slot].cap = nc;
        }
        if (new_lo < lo) memmove(q->e[slot].data + (lo - new_lo), q->e[slot].data, (size_t)(hi - lo));
        q->e[slot].dst = new_lo;
        memcpy(q->e[slot].data + (dst - new_lo), data, (size_t)n);
        q->e[slot].n = need;
        if (new_lo < q->lo) q->lo = new_lo;
        if (new_hi > q->hi) q->hi = new_hi;
    } else {
        if (q->n == VKA_UB_MAX) return 0;
        int i = q->n;
        if (n > q->e[i].cap) {
            uint64_t nc = n < 256 ? 256 : n * 2;
            uint8_t *p = (uint8_t *)realloc(q->e[i].data, (size_t)nc);
            if (!p) return 0;
            q->e[i].data = p;
            q->e[i].cap = nc;
        }
        memcpy(q->e[i].data, data, (size_t)n);
        q->e[i].dst = dst;
        q->e[i].n = n;
        if (!q->n) {
            q->lo = dst;
            q->hi = end;
        } else {
            if (dst < q->lo) q->lo = dst;
            if (end > q->hi) q->hi = end;
        }
        q->n++;
    }
    // PEANUTS: deferred uniform updates keep several shadows (vka_ub_defer.h)
    q->pmask |= vka_ub_pmask(dst, end);
    q->seq++;
    q->log[q->seq % VKA_UBL_N].lo = dst;
    q->log[q->seq % VKA_UBL_N].hi = end;
    if (changed) *changed = 1;
    return 1;
}
