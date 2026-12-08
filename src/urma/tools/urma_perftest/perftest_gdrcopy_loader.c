/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) Huawei Technologies Co., Ltd. 2024-2026. All rights reserved.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "perftest_gdrcopy_loader.h"
#include "perftest_metax_loader.h"

#include <dlfcn.h>
#include <link.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define GDR_LOG(fmt, ...) \
    (void)fprintf(stderr, "[gdrcopy] %s: " fmt "\n", __func__, ##__VA_ARGS__)

/* Minimal ABI mirror of gdrapi.h (v2.x). */
typedef struct gdr *gdr_t;

typedef struct gdr_mh_s {
    unsigned long h;
} gdr_mh_t;

typedef struct gdr_info_v2 {
    uint64_t va;
    uint64_t mapped_size;
    uint32_t page_size;
    uint64_t tm_cycles;
    uint32_t cycles_per_ms;
    unsigned mapped : 1;
    unsigned wc_mapping : 1;
    int mapping_type; /* gdr_mapping_type_t */
} gdr_info_t;

typedef gdr_t (*pfn_gdr_open)(void);
typedef int (*pfn_gdr_close)(gdr_t g);
typedef int (*pfn_gdr_pin_buffer)(gdr_t g, unsigned long addr, size_t size,
                                  uint64_t p2p_token, uint32_t va_space,
                                  gdr_mh_t *handle);
typedef int (*pfn_gdr_unpin_buffer)(gdr_t g, gdr_mh_t handle);
typedef int (*pfn_gdr_get_info)(gdr_t g, gdr_mh_t handle, gdr_info_t *info);
typedef int (*pfn_gdr_map)(gdr_t g, gdr_mh_t handle, void **va, size_t size);
typedef int (*pfn_gdr_unmap)(gdr_t g, gdr_mh_t handle, void *va, size_t size);
typedef int (*pfn_gdr_copy_from_mapping)(gdr_mh_t handle, void *h_ptr,
                                         void *map_d_ptr, size_t size);
typedef int (*pfn_gdr_copy_to_mapping)(gdr_mh_t handle, void *map_d_ptr,
                                       const void *h_ptr, size_t size);

static void *g_lib;
static gdr_t g_gdr;
static int g_loaded;
static int g_refcnt;

static pfn_gdr_open g_open;
static pfn_gdr_close g_close;
static pfn_gdr_pin_buffer g_pin_buffer;
static pfn_gdr_unpin_buffer g_unpin_buffer;
static pfn_gdr_get_info g_get_info;
static pfn_gdr_map g_map;
static pfn_gdr_unmap g_unmap;
static pfn_gdr_copy_from_mapping g_copy_from;
static pfn_gdr_copy_to_mapping g_copy_to;

static int env_disabled(void)
{
    const char *e = getenv("PERFTEST_DISABLE_GDRCOPY");

    return (e != NULL && e[0] == '1' && e[1] == '\0');
}

static int path_is_maca(const char *path)
{
    return path != NULL &&
           (strstr(path, "metax_lib") != NULL ||
            strstr(path, "/maca/") != NULL ||
            strstr(path, "/maca-") != NULL);
}

static int gdrapi_is_maca(void *lib, const char *hint)
{
    struct link_map *map = NULL;
    const char *path = hint;

    if (lib != NULL && dlinfo(lib, RTLD_DI_LINKMAP, &map) == 0 &&
        map != NULL && map->l_name != NULL && map->l_name[0] != '\0') {
        path = map->l_name;
    }
    if (path_is_maca(path)) {
        return 1;
    }
    /* MACA gdrapi imports/exports mcMemRemap; NVIDIA gdrcopy does not. */
    return (lib != NULL && dlsym(lib, "mcMemRemap") != NULL);
}

/*
 * RTLD_NOW: missing mcMemRemap → dlopen returns NULL instead of
 * "symbol lookup error" aborting the process on first gdr_open.
 */
static void *dlopen_gdrapi_now(const char *path)
{
    void *lib;

    (void)dlerror();
    lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    return lib;
}

static void *dlopen_selected_gdrapi(const char *path)
{
    void *lib;
    int maca;
    int want_maca = perftest_metax_is_loaded();

    lib = dlopen_gdrapi_now(path);
    if (lib == NULL) {
        return NULL;
    }
    maca = gdrapi_is_maca(lib, path);
    if (want_maca) {
        if (!maca) {
            GDR_LOG("skip NVIDIA libgdrapi %s (MetaX needs MACA gdrapi)", path);
            dlclose(lib);
            return NULL;
        }
        if (!perftest_metax_has_mc_mem_remap()) {
            GDR_LOG("skip MACA libgdrapi %s (libmcruntime has no mcMemRemap)",
                    path);
            dlclose(lib);
            return NULL;
        }
    } else if (maca) {
        GDR_LOG("skip MACA libgdrapi %s (not --gpu-mode=metax; would need mcMemRemap)",
                path);
        dlclose(lib);
        return NULL;
    }
    return lib;
}

static void add_path(const char **list, int *n, int cap, const char *p)
{
    int i;

    if (p == NULL || p[0] == '\0' || *n >= cap) {
        return;
    }
    for (i = 0; i < *n; i++) {
        if (strcmp(list[i], p) == 0) {
            return;
        }
    }
    list[(*n)++] = p;
}

static void *try_dlopen_gdrapi(const char **opened_path)
{
    static const char *const nvidia_candidates[] = {
        "libgdrapi.so.2",
        "libgdrapi.so",
        "/usr/local/lib/libgdrapi.so.2",
        "/usr/local/lib/libgdrapi.so",
        "/usr/local/lib64/libgdrapi.so.2",
        "/usr/local/lib64/libgdrapi.so",
        "/usr/lib64/libgdrapi.so.2",
        "/usr/lib64/libgdrapi.so",
        "/usr/lib/libgdrapi.so.2",
        "/usr/lib/libgdrapi.so",
        "/usr/lib/x86_64-linux-gnu/libgdrapi.so.2",
        "/usr/lib/x86_64-linux-gnu/libgdrapi.so",
        "/usr/lib/aarch64-linux-gnu/libgdrapi.so.2",
        "/usr/lib/aarch64-linux-gnu/libgdrapi.so",
        NULL,
    };
    const char *env = getenv("PERFTEST_GDRCOPY_LIB");
    const char *home = getenv("MACA_PATH");
    void *lib;
    static char opened_buf[512];
    int i;
    int n = 0;
    const char *ordered[32];
    static char maca_a[512];
    static char maca_b[512];
    static char maca_c[512];
    static char maca_d[512];
    static char maca_opt[512];
    static char maca_opt64[512];

    if (perftest_metax_is_loaded() && !perftest_metax_has_mc_mem_remap()) {
        GDR_LOG("MetaX runtime loaded but mcMemRemap missing — not opening libgdrapi");
        return NULL;
    }

    if (env != NULL && env[0] != '\0') {
        add_path(ordered, &n, 32, env);
    }
    if (perftest_metax_is_loaded()) {
        if (home != NULL && home[0] != '\0') {
            snprintf(maca_a, sizeof(maca_a), "%s/lib/libgdrapi.so.2", home);
            snprintf(maca_b, sizeof(maca_b), "%s/lib/libgdrapi.so", home);
            snprintf(maca_c, sizeof(maca_c), "%s/lib64/libgdrapi.so.2", home);
            snprintf(maca_d, sizeof(maca_d), "%s/lib64/libgdrapi.so", home);
            add_path(ordered, &n, 32, maca_a);
            add_path(ordered, &n, 32, maca_b);
            add_path(ordered, &n, 32, maca_c);
            add_path(ordered, &n, 32, maca_d);
        }
        snprintf(maca_opt, sizeof(maca_opt), "/opt/maca/lib/libgdrapi.so.2");
        snprintf(maca_opt64, sizeof(maca_opt64), "/opt/maca/lib64/libgdrapi.so.2");
        add_path(ordered, &n, 32, maca_opt);
        add_path(ordered, &n, 32, maca_opt64);
    }
    for (i = 0; nvidia_candidates[i] != NULL && n < 32; i++) {
        add_path(ordered, &n, 32, nvidia_candidates[i]);
    }

    for (i = 0; i < n; i++) {
        if (ordered[i][0] == '/' && access(ordered[i], R_OK) != 0) {
            continue;
        }
        lib = dlopen_selected_gdrapi(ordered[i]);
        if (lib != NULL) {
            snprintf(opened_buf, sizeof(opened_buf), "%s", ordered[i]);
            if (opened_path != NULL) {
                *opened_path = opened_buf;
            }
            return lib;
        }
    }
    return NULL;
}

int perftest_gdrcopy_loader_init(void)
{
    const char *opened = NULL;

    if (env_disabled()) {
        GDR_LOG("disabled by PERFTEST_DISABLE_GDRCOPY=1");
        return -1;
    }
    if (g_loaded) {
        g_refcnt++;
        return 0;
    }

    g_lib = try_dlopen_gdrapi(&opened);
    if (g_lib == NULL) {
        GDR_LOG("FAIL: dlopen libgdrapi — NVIDIA: install gdrcopy / "
                "PERFTEST_GDRCOPY_LIB=...; MetaX: MACA libgdrapi after "
                "libmcruntime with mcMemRemap, no PERFTEST_DISABLE_GDRCOPY");
        return -1;
    }

#define LOAD(sym, name)                                                        \
    do {                                                                       \
        g_##sym = (pfn_gdr_##sym)dlsym(g_lib, name);                           \
        if (g_##sym == NULL) {                                                 \
            GDR_LOG("FAIL: dlsym %s: %s", name, dlerror());                    \
            dlclose(g_lib);                                                    \
            g_lib = NULL;                                                      \
            return -1;                                                         \
        }                                                                      \
    } while (0)

    LOAD(open, "gdr_open");
    LOAD(close, "gdr_close");
    LOAD(pin_buffer, "gdr_pin_buffer");
    LOAD(unpin_buffer, "gdr_unpin_buffer");
    /* Prefer v2 info; fall back to historical gdr_get_info symbol. */
    g_get_info = (pfn_gdr_get_info)dlsym(g_lib, "gdr_get_info_v2");
    if (g_get_info == NULL) {
        g_get_info = (pfn_gdr_get_info)dlsym(g_lib, "gdr_get_info");
    }
    if (g_get_info == NULL) {
        GDR_LOG("FAIL: dlsym gdr_get_info(_v2): %s", dlerror());
        dlclose(g_lib);
        g_lib = NULL;
        return -1;
    }
    LOAD(map, "gdr_map");
    LOAD(unmap, "gdr_unmap");
#undef LOAD

    g_gdr = g_open();
    if (g_gdr == NULL) {
        GDR_LOG("FAIL: gdr_open (NVIDIA: lsmod | grep gdrdrv; "
                "MetaX: SDK gdr/kmod + libgdrapi matching libmcruntime)");
        dlclose(g_lib);
        g_lib = NULL;
        return -1;
    }

    g_copy_from = (pfn_gdr_copy_from_mapping)dlsym(g_lib, "gdr_copy_from_mapping");
    g_copy_to = (pfn_gdr_copy_to_mapping)dlsym(g_lib, "gdr_copy_to_mapping");

    g_loaded = 1;
    g_refcnt = 1;
    GDR_LOG("OK: %s opened, gdr handle ready (copy_to=%s copy_from=%s; "
            "WC *ptr is unsafe for write_lat flags)",
            opened != NULL ? opened : "libgdrapi",
            g_copy_to != NULL ? "yes" : "NO",
            g_copy_from != NULL ? "yes" : "NO");
    return 0;
}

void perftest_gdrcopy_loader_fini(void)
{
    if (!g_loaded) {
        return;
    }
    if (g_refcnt > 1) {
        g_refcnt--;
        return;
    }
    if (g_gdr != NULL && g_close != NULL) {
        (void)g_close(g_gdr);
        g_gdr = NULL;
    }
    if (g_lib != NULL) {
        dlclose(g_lib);
        g_lib = NULL;
    }
    g_loaded = 0;
    g_refcnt = 0;
    g_open = NULL;
    g_close = NULL;
    g_pin_buffer = NULL;
    g_unpin_buffer = NULL;
    g_get_info = NULL;
    g_map = NULL;
    g_unmap = NULL;
    g_copy_from = NULL;
    g_copy_to = NULL;
}

int perftest_gdrcopy_is_loaded(void)
{
    return g_loaded;
}

int perftest_gdrcopy_has_copy_ops(void)
{
    return g_loaded && g_copy_from != NULL && g_copy_to != NULL;
}

int perftest_gdrcopy_copy_from(perftest_gdr_mh_t mh_in, void *host, void *bar_ptr,
                               size_t n)
{
    gdr_mh_t mh;

    if (!perftest_gdrcopy_has_copy_ops() || host == NULL || bar_ptr == NULL ||
        n == 0) {
        return -1;
    }
    mh.h = mh_in.h;
    return g_copy_from(mh, host, bar_ptr, n);
}

int perftest_gdrcopy_copy_to(perftest_gdr_mh_t mh_in, void *bar_ptr,
                             const void *host, size_t n)
{
    gdr_mh_t mh;

    if (!perftest_gdrcopy_has_copy_ops() || host == NULL || bar_ptr == NULL ||
        n == 0) {
        return -1;
    }
    mh.h = mh_in.h;
    return g_copy_to(mh, bar_ptr, host, n);
}

int perftest_gdrcopy_map(void *gpu_va, size_t size, void **out_map_raw,
                         void **out_cpu_base, perftest_gdr_mh_t *out_mh)
{
    gdr_mh_t mh = { 0 };
    gdr_info_t info;
    void *map_va = NULL;
    uint64_t dptr;
    int rc;

    if (out_map_raw == NULL || out_cpu_base == NULL || out_mh == NULL ||
        gpu_va == NULL || size == 0) {
        return -1;
    }
    if (perftest_gdrcopy_loader_init() != 0) {
        return -1;
    }

    dptr = (uint64_t)(uintptr_t)gpu_va;
    rc = g_pin_buffer(g_gdr, (unsigned long)dptr, size, 0, 0, &mh);
    if (rc != 0) {
        GDR_LOG("FAIL: gdr_pin_buffer dptr=%p size=%zu rc=%d", gpu_va, size, rc);
        return -1;
    }

    rc = g_map(g_gdr, mh, &map_va, size);
    if (rc != 0 || map_va == NULL) {
        GDR_LOG("FAIL: gdr_map dptr=%p size=%zu rc=%d (need GPU-page align)",
                gpu_va, size, rc);
        (void)g_unpin_buffer(g_gdr, mh);
        return -1;
    }

    memset(&info, 0, sizeof(info));
    rc = g_get_info(g_gdr, mh, &info);
    if (rc != 0) {
        GDR_LOG("WARN: gdr_get_info rc=%d; using map_va as cpu base", rc);
        info.va = dptr;
        info.mapped_size = size;
    } else if (info.mapped_size == 0) {
        /*
         * MACA libgdrapi has been seen to return va==dptr and mapped_size==0
         * after a successful gdr_map. Rejecting that forced memcpy doorbells
         * and (if memcpy D2H blocks) a silent hang.
         */
        GDR_LOG("WARN: mapped_size=0 va=%#llx page=%u mapped=%u wc=%u; "
                "keep gdr_map va=%p and treat size=%zu as mapped",
                (unsigned long long)info.va, info.page_size,
                (unsigned)info.mapped, (unsigned)info.wc_mapping, map_va, size);
        if (info.va == 0) {
            info.va = dptr;
        }
        info.mapped_size = size;
    }

    if (dptr < info.va || dptr + size > info.va + info.mapped_size) {
        GDR_LOG("FAIL: dptr=%#llx size=%zu outside mapped [%#llx,+%#llx) map_va=%p",
                (unsigned long long)dptr, size,
                (unsigned long long)info.va,
                (unsigned long long)info.mapped_size, map_va);
        (void)g_unmap(g_gdr, mh, map_va, size);
        (void)g_unpin_buffer(g_gdr, mh);
        return -1;
    }

    *out_map_raw = map_va;
    *out_cpu_base = (char *)map_va + (size_t)(dptr - info.va);
    out_mh->h = mh.h;

    GDR_LOG("OK: dptr=%p -> cpu=%p map_raw=%p size=%zu info.va=%#llx "
            "mapped_size=%#llx page=%u wc=%u",
            gpu_va, *out_cpu_base, map_va, size,
            (unsigned long long)info.va,
            (unsigned long long)info.mapped_size, info.page_size,
            (unsigned)info.wc_mapping);
    return 0;
}

int perftest_gdrcopy_unmap(void *map_raw, size_t size, perftest_gdr_mh_t mh_in)
{
    gdr_mh_t mh;

    if (!g_loaded || g_gdr == NULL) {
        return -1;
    }
    mh.h = mh_in.h;
    if (map_raw != NULL && g_unmap != NULL) {
        (void)g_unmap(g_gdr, mh, map_raw, size);
    }
    if (g_unpin_buffer != NULL) {
        (void)g_unpin_buffer(g_gdr, mh);
    }
    return 0;
}
