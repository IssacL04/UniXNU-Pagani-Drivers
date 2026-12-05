// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <IOKit/IOLib.h>
#include <sys/fcntl.h>
#include <sys/vnode.h>
#include "SensorsRpc.h"

// Snapshot the installation's pack before publishing any entry to the DSP. All
// subsequent reads use this private copy, including after a Data remount.
struct SensorCalibrationFile {
    static constexpr char path[] = "/private/var/ngpu/sensors/pack.bin";
    static constexpr size_t limit = 16u << 20; // Existing PKX110 Data seed pack limit.
    uint8_t *bytes = nullptr;
    size_t length = 0;
    int load(vnode_t file, vfs_context_t context) {
        struct vnode_attr attr;
        VATTR_INIT(&attr);
        VATTR_WANTED(&attr, va_data_size);
        if (!vnode_isreg(file) || vnode_getattr(file, &attr, context) ||
            !VATTR_IS_SUPPORTED(&attr, va_data_size) || attr.va_data_size < SSP_HEADER || attr.va_data_size > limit)
            return SsrPackError;
        size_t size = static_cast<size_t>(attr.va_data_size);
        uint8_t *copy = static_cast<uint8_t *>(IOMallocData(size));
        if (!copy) return SsrPackError;
        size_t off = 0;
        while (off < size) {
            int n = static_cast<int>(size - off > SSR_BOUNCE ? SSR_BOUNCE : size - off), remaining = 0;
            if (vn_rdwr(UIO_READ, file, reinterpret_cast<caddr_t>(copy + off), n, off, UIO_SYSSPACE, 0,
                        vfs_context_ucred(context), &remaining, vfs_context_proc(context)) ||
                remaining < 0 || remaining >= n) break;
            off += static_cast<size_t>(n - remaining);
        }
        SspHeader header;
        if (off != size || ssp_header(copy, SSP_HEADER, &header) || header.total != size) {
            IOFreeData(copy, size);
            return SsrPackError;
        }
        bytes = copy;
        length = size;
        return SsrPackOk;
    }

    int size(uint64_t *out) {
        if (!bytes) {
            vnode_t root = vfs_rootvnode();
            if (!root) return SsrPackNotYet;
            vnode_put(root);
            vfs_context_t context = vfs_context_create(nullptr);
            if (!context) return SsrPackError;
            vnode_t file = NULLVP;
            const int flags = FREAD | FNONBLOCK | O_NOFOLLOW_ANY;
            int error = vnode_open(path, flags, 0, VNODE_LOOKUP_NOFOLLOW_ANY, &file, context);
            int result = SsrPackNotYet;
            if (!error) {
                result = load(file, context);
                vnode_close(file, flags, context);
            } else if (error != ENOENT && error != ENOTDIR) result = SsrPackError;
            vfs_context_rele(context);
            if (result != SsrPackOk) return result;
        }
        *out = length;
        return SsrPackOk;
    }

    int read(uint64_t offset, void *out, uint32_t count) const {
        if (!bytes || !out || offset > length || count > length - offset) return -1;
        memcpy(out, bytes + offset, count);
        return 0;
    }

    void release() {
        if (bytes) IOFreeData(bytes, length);
        bytes = nullptr;
        length = 0;
    }
};
