// SPDX-License-Identifier: MIT
//
// A write-only VFS device, /dev/sshd, that a console command's thread-local
// output stream (console.cpp) is opened on while it runs for an SSH session
// (SPEC.md §10.5.8). Writes go to sshd_out_write() (sshd.cpp), which queues
// them for the session or drops them; nothing here blocks for long.
//
// C rather than C++: esp_vfs_fs_ops_t keeps its operations in anonymous
// unions, which C's designated initializers fill directly.
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>

#include "esp_vfs.h"
#include "esp_vfs_ops.h"
#include "sdkconfig.h"

#if CONFIG_DFU32_SSH

ssize_t sshd_out_write(const void* data, size_t size);

static ssize_t vfs_write(void* ctx, int fd, const void* data, size_t size) {
    (void)ctx;
    (void)fd;
    return sshd_out_write(data, size);
}

static int vfs_open(void* ctx, const char* path, int flags, int mode) {
    (void)ctx;
    (void)path;
    (void)flags;
    (void)mode;
    return 0;  // one stream; every open gets local fd 0
}

static int vfs_close(void* ctx, int fd) {
    (void)ctx;
    (void)fd;
    return 0;
}

static int vfs_fstat(void* ctx, int fd, struct stat* st) {
    (void)ctx;
    (void)fd;
    memset(st, 0, sizeof(*st));
    st->st_mode = S_IFCHR;
    return 0;
}

static int vfs_fsync(void* ctx, int fd) {
    (void)ctx;
    (void)fd;
    return 0;
}

static const esp_vfs_fs_ops_t s_ops = {
    .write_p = vfs_write,
    .open_p = vfs_open,
    .close_p = vfs_close,
    .fstat_p = vfs_fstat,
    .fsync_p = vfs_fsync,
};

esp_err_t sshd_vfs_register(void) {
    return esp_vfs_register_fs("/dev/sshd", &s_ops, ESP_VFS_FLAG_STATIC | ESP_VFS_FLAG_CONTEXT_PTR, NULL);
}

#endif  // CONFIG_DFU32_SSH
