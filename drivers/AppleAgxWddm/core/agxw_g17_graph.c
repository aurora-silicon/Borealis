/* SPDX-License-Identifier: MIT */
/* Original ownership/serialization adapter. Initialization constants come from
 * public Linux's dual-licensed m5/initdata.rs, using the MIT option. */
#include "agxw_g17_graph.h"
#include "agxw_g17_generated.h"
#include <string.h>
#define PAGE UINT64_C(0x4000)
#define PHYSICAL_END (UINT64_C(1) << 42)
_Static_assert(sizeof(g17_objects) / sizeof(g17_objects[0]) == AGXW_G17_OBJECT_COUNT,
               "object count");
_Static_assert(sizeof(g17_mappings) / sizeof(g17_mappings[0]) == AGXW_G17_MAPPING_COUNT,
               "map count");
static int overlap(uint64_t a, uint64_t an, uint64_t b, uint64_t bn)
{
    return a < b + bn && b < a + an;
}
static int plan_valid(void)
{
    for (size_t i = 0; i < AGXW_G17_MAPPING_COUNT; i++)
    {
        const struct g17_mapping *m = &g17_mappings[i];
        uint64_t bytes = (uint64_t)m->pages * PAGE;
        if (!m->pages || m->pages > AGXW_G17_MAX_OBJECT_PAGES || (m->va & (PAGE - 1)) ||
            bytes > UINT64_MAX - m->va || m->protection > 5)
            return 0;
        if (m->object == UINT32_MAX)
        {
            if ((m->physical & (PAGE - 1)) || m->physical >= PHYSICAL_END ||
                bytes > PHYSICAL_END - m->physical)
                return 0;
        }
        else if (m->object >= AGXW_G17_OBJECT_COUNT ||
                 bytes != g17_objects[m->object].bytes)
            return 0;
        for (size_t j = 0; j < i; j++)
            if (overlap(m->va, bytes, g17_mappings[j].va,
                        (uint64_t)g17_mappings[j].pages * PAGE))
                return 0;
    }
    for (size_t i = 0; i < sizeof(g17_words) / sizeof(g17_words[0]); i++)
    {
        const struct g17_word_run *w = &g17_words[i];
        if (w->object >= AGXW_G17_OBJECT_COUNT ||
            w->offset > g17_objects[w->object].bytes ||
            (uint64_t)w->count * 4 > g17_objects[w->object].bytes - w->offset)
            return 0;
    }
    return 1;
}
const struct agxw_g17_object_info *agxw_g17_object(uint32_t object)
{
    return object < AGXW_G17_OBJECT_COUNT ? &g17_objects[object] : NULL;
}
void agxw_g17_graph_init(struct agxw_g17_graph *g)
{
    if (g)
        memset(g, 0, sizeof(*g));
}
static int buffer_valid(const struct agxw_g17_graph *g, uint32_t id)
{
    const struct agxw_g17_buffer *b = &g->buffers[id];
    if (!b->cpu || !b->pages || !b->cookie ||
        b->page_count != g17_objects[id].bytes / PAGE ||
        g17_objects[id].bytes > UINTPTR_MAX - (uintptr_t)b->cpu)
        return 0;
    for (uint32_t j = 0; j < id; j++)
    {
        const struct agxw_g17_buffer *p = &g->buffers[j];
        if (b->cookie == p->cookie || overlap((uintptr_t)b->cpu, g17_objects[id].bytes,
                                              (uintptr_t)p->cpu, g17_objects[j].bytes))
            return 0;
    }
    for (uint32_t n = 0; n < b->page_count; n++)
    {
        if (!b->pages[n] || (b->pages[n] & (PAGE - 1)) || b->pages[n] >= PHYSICAL_END)
            return 0;
        for (uint32_t j = 0; j <= id; j++)
            for (uint32_t k = 0; k < (j == id ? n : g->buffers[j].page_count); k++)
                if (b->pages[n] == g->buffers[j].pages[k])
                    return 0;
    }
    return 1;
}
static void put32(void *buffer, size_t offset, uint32_t value)
{
    unsigned char *p = (unsigned char *)buffer + offset;
    for (unsigned i = 0; i < 4; i++)
        p[i] = (unsigned char)(value >> (8 * i));
}
int agxw_g17_graph_build(struct agxw_g17_graph *g, const struct agxw_g17_ops *ops,
                         uint32_t profile, uint64_t timestamp)
{
    if (!g || !ops || !ops->context || !ops->allocate || !ops->release || !ops->sync ||
        profile != AGXW_G17_PROFILE_25G76 || g->state != AGXW_G17_EMPTY ||
        g->owned_count || !plan_valid())
        return AGXW_G17_ARGUMENT;
    g->ops = *ops;
    g->state = AGXW_G17_PREPARED;
    for (uint32_t i = 0; i < AGXW_G17_OBJECT_COUNT; i++)
    {
        struct agxw_g17_buffer *b = &g->buffers[i];
        int status =
            ops->allocate(ops->context, i, (uint32_t)(g17_objects[i].bytes / PAGE), b);
        if (status)
        {
            g->platform_error = status;
            if (b->cpu || b->pages || b->cookie || b->page_count)
            {
                g->owned_count = i + 1;
                g->state = AGXW_G17_RETAINED;
                return AGXW_G17_OWNERSHIP;
            }
            if (agxw_g17_graph_release(g, NULL, 0))
                return AGXW_G17_CLEANUP;
            return AGXW_G17_ALLOCATION;
        }
        g->owned_count = i + 1;
        /* Malformed ownership metadata is not a safe release contract. */
        if (!buffer_valid(g, i))
        {
            g->state = AGXW_G17_RETAINED;
            return AGXW_G17_OWNERSHIP;
        }
        memset(b->cpu, 0, g17_objects[i].bytes);
    }
    for (size_t i = 0; i < sizeof(g17_words) / sizeof(g17_words[0]); i++)
    {
        const struct g17_word_run *w = &g17_words[i];
        for (uint32_t n = 0; n < w->count; n++)
            put32(g->buffers[w->object].cpu, w->offset + (size_t)n * 4, w->value);
    }
    /* Public M5PolicyBindings.boot_timestamp, not a captured boot's value. */
    put32(g->buffers[3].cpu, 0xb75c, (uint32_t)timestamp);
    put32(g->buffers[3].cpu, 0xb760, (uint32_t)(timestamp >> 32));
    return AGXW_G17_OK;
}
static struct ntasi_agx_uat_prot protection(uint32_t id)
{
    struct ntasi_agx_uat_prot p = {1, 1, 0, 0, 2, 0, 1};
    if (id == 1 || id == 2 || id == 3 || id == 5)
        p.uxn = 1;
    if (id == 2)
        p.attridx = 0;
    if (id == 3)
        p.ap = 2;
    if (id == 4 || id == 5)
        p.attridx = 1;
    return p;
}
static const uint64_t *mapping_pages(const struct agxw_g17_graph *g,
                                     const struct g17_mapping *m,
                                     uint64_t scratch[AGXW_G17_MAX_OBJECT_PAGES])
{
    if (m->object != UINT32_MAX)
        return g->buffers[m->object].pages;
    for (uint32_t i = 0; i < m->pages; i++)
        scratch[i] = m->physical + (uint64_t)i * PAGE;
    return scratch;
}
static int unbind(struct agxw_g17_graph *g, struct ntasi_agx_uat_path_snapshot *journal,
                  size_t count)
{
    while (g->mapped_count)
    {
        const struct g17_mapping *m = &g17_mappings[g->mapped_count - 1];
        int status =
            agxw_kernel_uat_unmap_pages(g->mapper, m->va, m->pages, journal, count);
        if (status)
        {
            g->platform_error = status;
            g->state = AGXW_G17_RETAINED;
            return AGXW_G17_CLEANUP;
        }
        g->mapped_count--;
    }
    g->mapper = NULL;
    g->state = AGXW_G17_PREPARED;
    return 0;
}
int agxw_g17_graph_bind(struct agxw_g17_graph *g, struct agxw_kernel_uat_mapper *mapper,
                        struct ntasi_agx_uat_path_snapshot *journal, size_t count)
{
    uint64_t scratch[AGXW_G17_MAX_OBJECT_PAGES];
    struct ntasi_agx_uat_params geometry = {42, 42};
    if (!g || g->state != AGXW_G17_PREPARED ||
        g->owned_count != AGXW_G17_OBJECT_COUNT || !mapper || !mapper->configured ||
        mapper->geometry_id != 1 || mapper->recovery_required || !journal ||
        count < AGXW_G17_MAX_OBJECT_PAGES || g->mapped_count)
        return AGXW_G17_ARGUMENT;
    /* A missing mapping is the required public pre-handoff state. Transport
     * or corrupt-table errors are not evidence that the sentinel is absent. */
    uint64_t sentinel_pa = 0, sentinel_pte = 0;
    if (agxw_kernel_uat_translate(mapper, UINT64_C(0xfffffc20c07e0000), &sentinel_pa,
                                  &sentinel_pte) != NTASI_AGX_UAT_ERR_UNMAPPED)
        return AGXW_G17_MAPPING;
    /* The generic mapper supports idempotent maps, but that does not transfer
     * ownership of firmware-adopted PTEs. This owner creates only absent leaves. */
    for (uint32_t i = 0; i < AGXW_G17_MAPPING_COUNT; i++)
    {
        const struct g17_mapping *m = &g17_mappings[i];
        for (uint32_t n = 0; n < m->pages; n++)
        {
            uint64_t existing_pa = 0, existing_pte = 0;
            if (agxw_kernel_uat_translate(mapper, m->va + (uint64_t)n * PAGE,
                                          &existing_pa,
                                          &existing_pte) != NTASI_AGX_UAT_ERR_UNMAPPED)
                return AGXW_G17_MAPPING;
        }
    }
    for (uint32_t i = 0; i < AGXW_G17_OBJECT_COUNT; i++)
    {
        if (!buffer_valid(g, i))
        {
            g->state = AGXW_G17_RETAINED;
            return AGXW_G17_OWNERSHIP;
        }
        int status = g->ops.sync(g->ops.context, &g->buffers[i]);
        if (status)
        {
            g->platform_error = status;
            return AGXW_G17_MAPPING;
        }
    }
    g->mapper = mapper;
    for (uint32_t i = 0; i < AGXW_G17_MAPPING_COUNT; i++)
    {
        const struct g17_mapping *m = &g17_mappings[i];
        const uint64_t *pages = mapping_pages(g, m, scratch);
        struct ntasi_agx_uat_prot p = protection(m->protection);
        int status = agxw_kernel_uat_map_pages(mapper, m->va, pages, m->pages, &p,
                                               journal, count);
        if (status)
        {
            g->platform_error = status;
            if (mapper->recovery_required)
            {
                g->state = AGXW_G17_RETAINED;
                return AGXW_G17_OWNERSHIP;
            }
            if (unbind(g, journal, count))
                return AGXW_G17_CLEANUP;
            return AGXW_G17_MAPPING;
        }
        g->mapped_count++;
    }
    /* Verify every materialized page and each alias against the owned backing,
     * including protection. This uses the actual UAT walker, not metadata. */
    for (uint32_t i = 0; i < AGXW_G17_MAPPING_COUNT; i++)
    {
        const struct g17_mapping *m = &g17_mappings[i];
        const uint64_t *pages = mapping_pages(g, m, scratch);
        struct ntasi_agx_uat_prot p = protection(m->protection);
        for (uint32_t n = 0; n < m->pages; n++)
        {
            uint64_t actual = 0, pte = 0, expected = 0;
            if (agxw_kernel_uat_translate(mapper, m->va + (uint64_t)n * PAGE, &actual,
                                          &pte) ||
                ntasi_agx_uat_pte_encode(&geometry, pages[n], &p, &expected) ||
                actual != pages[n] || pte != expected)
            {
                if (unbind(g, journal, count))
                    return AGXW_G17_CLEANUP;
                return AGXW_G17_MAPPING;
            }
        }
    }
    g->state = AGXW_G17_BOUND;
    return 0;
}
int agxw_g17_graph_release(struct agxw_g17_graph *g,
                           struct ntasi_agx_uat_path_snapshot *journal, size_t count)
{
    if (!g)
        return AGXW_G17_ARGUMENT;
    if (g->state == AGXW_G17_PUBLISHED || g->state == AGXW_G17_RETAINED)
        return AGXW_G17_OWNERSHIP;
    if (g->mapped_count && (!journal || count < AGXW_G17_MAX_OBJECT_PAGES))
        return AGXW_G17_ARGUMENT;
    if (g->mapped_count && unbind(g, journal, count))
        return AGXW_G17_CLEANUP;
    while (g->owned_count)
    {
        struct agxw_g17_buffer *b = &g->buffers[g->owned_count - 1];
        int status = g->ops.release(g->ops.context, b);
        if (status)
        {
            g->platform_error = status;
            return AGXW_G17_CLEANUP;
        }
        memset(b, 0, sizeof(*b));
        g->owned_count--;
    }
    agxw_g17_graph_init(g);
    return 0;
}
int agxw_g17_graph_retain(struct agxw_g17_graph *g, int published)
{
    if (!g || !g->owned_count || (published && g->state != AGXW_G17_BOUND))
        return AGXW_G17_ARGUMENT;
    g->state = published ? AGXW_G17_PUBLISHED : AGXW_G17_RETAINED;
    return 0;
}
