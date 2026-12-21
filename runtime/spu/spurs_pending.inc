__declspec(thread) spurs_candidate *spurs_ahead;
__declspec(thread) const spurs_transfer_plan *spurs_plan_leader;
spurs_profile_table spurs_profiles;
__declspec(thread) spurs_profile *spurs_leader_profile;
static void spurs_disable_profile(const char *reason) {
    spurs_profile *p = spurs_ahead ? spurs_ahead->profile : spurs_leader_profile;
    if (p && __atomic_exchange_n(&p->state, spurs_DISABLED, __ATOMIC_ACQ_REL) != spurs_DISABLED)
        fprintf(stderr, "[spurs-profile] serial image=%d addr=%x reason=%s\n", p->image, p->addr,
                reason);
}
static __declspec(thread) spurs_put_trace *spurs_probe;
static int spurs_auto_enabled(void) {
    static int state;
    int v = __atomic_load_n(&state, __ATOMIC_ACQUIRE);
    if (!v) {
        const char *s = getenv("SPURS_ORDERED_AUTO");
        v = (s && !strcmp(s, "1") && !getenv("SPU_LOCKSTEP")) ? 1 : -1;
        __atomic_store_n(&state, v, __ATOMIC_RELEASE);
    }
    return v == 1;
}
static int spurs_local_channel(unsigned ch) {
    switch (ch) {
    case MFC_LSA:
    case MFC_EAH:
    case MFC_EAL:
    case MFC_Size:
    case MFC_TagID:
    case MFC_Cmd:
    case MFC_WrTagMask:
    case MFC_WrTagUpdate:
    case MFC_RdTagStat:
        return 1;
    default:
        return 0;
    }
}

/* Per-host-thread instrumentation in the lifted units. An unsupported
   channel invalidates the whole mask before any potential LS mutation. */
__declspec(thread) uint64_t spurs_dirty_pages;
__declspec(thread) spu_context *spurs_deferred_context;
static int validate_ahead(void) {
    spurs_candidate *a = spurs_ahead;
    if (!a || a->checked)
        return !a || !a->invalid;
    long turn;
    a->early = !__atomic_load_n(&a->turn, __ATOMIC_ACQUIRE);
    unsigned spin = 0;
    while (!(turn = __atomic_load_n(&a->turn, __ATOMIC_ACQUIRE))) {
        if (++spin == 2000000) {
            a->invalid = a->checked = 1;
            return 0;
        }
        _mm_pause();
    }
    spurs_deferred_context = NULL;
    a->checked = 1;
    a->invalid = (turn != 1 || spurs_profile_state(a->profile) != spurs_QUALIFIED ||
                  g64(a->pc) != a->d || memcmp(vm_base + a->d, a->desc, a->ds) ||
                  spurs_profile_state(a->prior[0]) != spurs_QUALIFIED ||
                  (a->prior[1] && spurs_profile_state(a->prior[1]) != spurs_QUALIFIED) ||
                  (a->prior[2] && spurs_profile_state(a->prior[2]) != spurs_QUALIFIED) ||
                  (a->prior[3] && spurs_profile_state(a->prior[3]) != spurs_QUALIFIED) ||
                  memcmp(vm_base + a->code, a->profile->trained.program, a->profile->bytes));
    for (unsigned i = 0; !a->invalid && i < a->plan.count + a->plan.cache; i++) {
        const spurs_plan_span *v = a->plan.v + i;
        a->invalid = memcmp(vm_base + v->base, a->bytes + v->offset, v->len) != 0;
    }
    return !a->invalid;
}
extern void spu_halt(spu_context *);
/* Called after spurs_ordered_channel and before the original channel write.
   Current job already owns its turn: never replay its earlier effects. */
void spurs_inspect_command(spu_context *c, uint32_t cmd) {
    const spurs_transfer_plan *p = spurs_ahead ? &spurs_ahead->plan : spurs_plan_leader;
    if (cmd != 32)
        spurs_dirty_pages = UINT64_MAX;
    if (spurs_probe)
        spurs_observe_put(spurs_probe, cmd, c->mfc_eah, c->mfc_eal, c->mfc_size);
    if (p && !spurs_plan_put(p, cmd, c->mfc_eah, c->mfc_eal, c->mfc_size))
        spurs_disable_profile("DMA");
}
/* No channel effects until input recheck and ordered grant. */
typedef struct {
    unsigned ls, tag;
} spurs_pending_put;
static __declspec(thread) struct {
    unsigned n;
    spurs_pending_put v[128];
    unsigned char bytes[16384];
} pending_puts;
extern void spu_wrch(spu_context *, uint32_t, u128);
static int spurs_commit_pending(spu_context *c) {
    if (!validate_ahead())
        return 0;
    if (!pending_puts.n)
        return 1;
    spurs_transfer_plan *p = &spurs_ahead->plan;
    unsigned n = pending_puts.n;
    pending_puts.n = 0;
    for (unsigned i = 0; i < n; i++)
        if (memcmp(c->ls + pending_puts.v[i].ls, pending_puts.bytes + i * p->width, p->width)) {
            spurs_ahead->invalid = 1;
            spurs_disable_profile("LS changed");
            return 0;
        }
    unsigned ls = c->mfc_lsa, hi = c->mfc_eah, ea = c->mfc_eal, sz = c->mfc_size, tag = c->mfc_tag;
    u128 value = {0};
    value._u32[0] = 32;
    for (unsigned i = 0; i < n; i++) {
        c->mfc_lsa = pending_puts.v[i].ls;
        c->mfc_eah = 0;
        c->mfc_eal = p->ea[i];
        c->mfc_size = p->width;
        c->mfc_tag = pending_puts.v[i].tag;
        spu_wrch(c, MFC_Cmd, value);
    }
    c->mfc_lsa = ls;
    c->mfc_eah = hi;
    c->mfc_eal = ea;
    c->mfc_size = sz;
    c->mfc_tag = tag;
    return 1;
}
int spurs_stage_channel(spu_context *c, unsigned ch, unsigned val) {
    if (!spurs_ahead || spurs_ahead->checked || !spurs_ahead->plan.records)
        return 0;
    switch (ch) {
    case MFC_LSA:
        c->mfc_lsa = val;
        return 1;
    case MFC_EAH:
        c->mfc_eah = val;
        return 1;
    case MFC_EAL:
        c->mfc_eal = val;
        return 1;
    case MFC_Size:
        c->mfc_size = val;
        return 1;
    case MFC_TagID:
        c->mfc_tag = val & 31;
        return 1;
    case MFC_Cmd: {
        spurs_transfer_plan *p = &spurs_ahead->plan;
        if (__atomic_load_n(&spurs_ahead->turn, __ATOMIC_ACQUIRE))
            return 0;
        unsigned i = pending_puts.n;
        if (val != 32 || c->mfc_eah || i >= p->records || c->mfc_eal != p->ea[i] ||
            c->mfc_size != p->width || c->mfc_lsa > SPU_LS_SIZE - p->width || (c->mfc_lsa & 15)) {
            spurs_disable_profile("record mismatch");
            spurs_ahead->invalid = spurs_ahead->checked = 1;
            spu_halt(c);
            return 1;
        }
        pending_puts.v[i] = (spurs_pending_put){c->mfc_lsa, c->mfc_tag};
        memcpy(pending_puts.bytes + i * p->width, c->ls + c->mfc_lsa, p->width);
        pending_puts.n++;
        return 1;
    }
    default:
        return 0;
    }
}
void spurs_ordered_channel(spu_context *c, unsigned ch) {
    if (!spurs_local_channel(ch))
        spurs_dirty_pages = UINT64_MAX;
    if (spurs_probe) {
        spurs_probe->channels++;
        if (!spurs_local_channel(ch))
            spurs_probe->bad = 1;
    }
    if (spurs_ahead && !spurs_commit_pending(c))
        spu_halt(c);
    if ((spurs_ahead || spurs_plan_leader) && !spurs_local_channel(ch))
        spurs_disable_profile("channel");
}
