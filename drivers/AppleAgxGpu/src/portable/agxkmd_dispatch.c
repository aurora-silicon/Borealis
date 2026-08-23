/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "agxkmd_dispatch.h"

int agxkmd_ioctl_id_from_ctl(uint32_t ctl, uint32_t *out_id)
{
    if (out_id == NULL)
        return -1;

    for (uint32_t id = 0; id < AGXKMD_IOCTL_ID_COUNT; id++) {
        if (NTASI_KMD_UAPI_CTL(id) == ctl) {
            *out_id = id;
            return 0;
        }
    }
    return -1;
}

bool agxkmd_ioctl_allowed_after_device_loss(uint32_t id)
{
    switch (id) {
    case NTASI_KMD_UAPI_GET_PARAMS:
    case NTASI_KMD_UAPI_GET_TIME:
    case NTASI_KMD_UAPI_VM_DESTROY:
    case NTASI_KMD_UAPI_GEM_MMAP_OFFSET:
    case NTASI_KMD_UAPI_GEM_BIND_OBJECT:
    case NTASI_KMD_UAPI_QUEUE_DESTROY:
    case NTASI_KMD_UAPI_EXT_SYNCOBJ_DESTROY:
    case NTASI_KMD_UAPI_EXT_GEM_CLOSE:
    case NTASI_KMD_UAPI_EXT_GEM_MMAP:
    case NTASI_KMD_UAPI_EXT_GEM_MUNMAP:
        return true;
    default:
        return false;
    }
}
