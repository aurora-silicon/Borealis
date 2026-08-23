/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "kmd_uapi.h"

uint32_t ntasi_kmd_uapi_ioc(uint32_t dir, uint32_t type, uint32_t nr, uint32_t size)
{
    return NTASI_KMD_UAPI_IOC(dir, type, nr, size);
}

uint32_t ntasi_kmd_uapi_asahi_ioctl(uint32_t dir, uint32_t asahi_id, uint32_t struct_size)
{
    return ntasi_kmd_uapi_ioc(dir, NTASI_KMD_UAPI_DRM_IOCTL_BASE,
                               NTASI_KMD_UAPI_DRM_COMMAND_BASE + asahi_id, struct_size);
}

/* -------------------------------------------------------------------------
 * ntasi_kmd_uapi_cmd_to_ctl() (kmd_uapi.h, SS5.4 doc comment): a fixed table
 * of every recognized `drm_cmd` literal -> its internal ntasi id (0-10 from
 * `enum ntasi_kmd_uapi_ioctl_id`, 11-22 from `enum
 * ntasi_kmd_uapi_ext_ioctl_id`). The table itself is the only place cmd
 * values and ids are associated; in_size/out_size are derived generically
 * from the matched cmd's own dir+size bits (see the header comment), so
 * there is nothing else that could disagree with the pinned literals.
 * ------------------------------------------------------------------------- */
struct ntasi_kmd_uapi_cmd_map_entry {
    uint32_t drm_cmd;
    uint32_t id;
};

static const struct ntasi_kmd_uapi_cmd_map_entry ntasi_kmd_uapi_cmd_map[] = {
    /* PART 1: the 11 pinned asahi ioctls (kmd_uapi.h:496-568). */
    { NTASI_KMD_UAPI_IOCTL_GET_PARAMS, NTASI_KMD_UAPI_GET_PARAMS },
    { NTASI_KMD_UAPI_IOCTL_GET_TIME, NTASI_KMD_UAPI_GET_TIME },
    { NTASI_KMD_UAPI_IOCTL_VM_CREATE, NTASI_KMD_UAPI_VM_CREATE },
    { NTASI_KMD_UAPI_IOCTL_VM_DESTROY, NTASI_KMD_UAPI_VM_DESTROY },
    { NTASI_KMD_UAPI_IOCTL_VM_BIND, NTASI_KMD_UAPI_VM_BIND },
    { NTASI_KMD_UAPI_IOCTL_GEM_CREATE, NTASI_KMD_UAPI_GEM_CREATE },
    { NTASI_KMD_UAPI_IOCTL_GEM_MMAP_OFFSET, NTASI_KMD_UAPI_GEM_MMAP_OFFSET },
    { NTASI_KMD_UAPI_IOCTL_GEM_BIND_OBJECT, NTASI_KMD_UAPI_GEM_BIND_OBJECT },
    { NTASI_KMD_UAPI_IOCTL_QUEUE_CREATE, NTASI_KMD_UAPI_QUEUE_CREATE },
    { NTASI_KMD_UAPI_IOCTL_QUEUE_DESTROY, NTASI_KMD_UAPI_QUEUE_DESTROY },
    { NTASI_KMD_UAPI_IOCTL_SUBMIT, NTASI_KMD_UAPI_SUBMIT },
    /* PART 2: the 12 Windows-extension ioctls (kmd_uapi.h, ids 11-22). */
    { NTASI_KMD_UAPI_IOCTL_SYNCOBJ_CREATE, NTASI_KMD_UAPI_EXT_SYNCOBJ_CREATE },
    { NTASI_KMD_UAPI_IOCTL_SYNCOBJ_DESTROY, NTASI_KMD_UAPI_EXT_SYNCOBJ_DESTROY },
    { NTASI_KMD_UAPI_IOCTL_SYNCOBJ_SIGNAL, NTASI_KMD_UAPI_EXT_SYNCOBJ_SIGNAL },
    { NTASI_KMD_UAPI_IOCTL_SYNCOBJ_RESET, NTASI_KMD_UAPI_EXT_SYNCOBJ_RESET },
    { NTASI_KMD_UAPI_IOCTL_SYNCOBJ_TIMELINE_SIGNAL, NTASI_KMD_UAPI_EXT_SYNCOBJ_TIMELINE_SIGNAL },
    { NTASI_KMD_UAPI_IOCTL_SYNCOBJ_TIMELINE_WAIT, NTASI_KMD_UAPI_EXT_SYNCOBJ_TIMELINE_WAIT },
    { NTASI_KMD_UAPI_IOCTL_SYNCOBJ_WAIT, NTASI_KMD_UAPI_EXT_SYNCOBJ_WAIT },
    { NTASI_KMD_UAPI_IOCTL_SYNCOBJ_QUERY, NTASI_KMD_UAPI_EXT_SYNCOBJ_QUERY },
    { NTASI_KMD_UAPI_IOCTL_SYNCOBJ_TRANSFER, NTASI_KMD_UAPI_EXT_SYNCOBJ_TRANSFER },
    { NTASI_KMD_UAPI_IOCTL_GEM_CLOSE, NTASI_KMD_UAPI_EXT_GEM_CLOSE },
    { NTASI_KMD_UAPI_IOCTL_GEM_MMAP, NTASI_KMD_UAPI_EXT_GEM_MMAP },
    { NTASI_KMD_UAPI_IOCTL_GEM_MUNMAP, NTASI_KMD_UAPI_EXT_GEM_MUNMAP },
};

#define NTASI_KMD_UAPI_CMD_MAP_COUNT \
    (sizeof(ntasi_kmd_uapi_cmd_map) / sizeof(ntasi_kmd_uapi_cmd_map[0]))

int ntasi_kmd_uapi_cmd_to_ctl(uint32_t drm_cmd, uint32_t *ctl, uint32_t *in_size,
                               uint32_t *out_size)
{
    if (ctl == NULL || in_size == NULL || out_size == NULL)
        return -1;

    for (size_t i = 0; i < NTASI_KMD_UAPI_CMD_MAP_COUNT; i++) {
        if (ntasi_kmd_uapi_cmd_map[i].drm_cmd != drm_cmd)
            continue;

        {
            uint32_t dir_mask = (1u << NTASI_KMD_UAPI_IOC_DIRBITS) - 1u;
            uint32_t size_mask = (1u << NTASI_KMD_UAPI_IOC_SIZEBITS) - 1u;
            uint32_t dir = (drm_cmd >> NTASI_KMD_UAPI_IOC_DIRSHIFT) & dir_mask;
            uint32_t size = (drm_cmd >> NTASI_KMD_UAPI_IOC_SIZESHIFT) & size_mask;

            *ctl = NTASI_KMD_UAPI_CTL(ntasi_kmd_uapi_cmd_map[i].id);
            *in_size = (dir & (uint32_t)NTASI_KMD_UAPI_IOCTL_DIR_WRITE) ? size : 0u;
            *out_size = (dir & (uint32_t)NTASI_KMD_UAPI_IOCTL_DIR_READ) ? size : 0u;
        }
        return 0;
    }

    return -1;
}
