#ifndef VIDEOROLL_STORAGE_H
#define VIDEOROLL_STORAGE_H

#include "videoroll/error.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

bool vr_storage_key_valid(const char *storage_key, size_t key_length);

/* Reads a regular file below the configured root without following symlinks. */
bool vr_storage_read_file(const char *storage_root, const char *storage_key,
                         size_t max_bytes, char **contents,
                         size_t *contents_length, vr_error *error);

/* Metadata only: distinguish missing, existing non-media and nonempty regular
 * leaf, with pinned parents and no symlink following. Never opens file data. */
bool vr_storage_probe_leaf(const char *storage_root,const char *storage_key,
    bool *exists,bool *regular,bool *nonempty,vr_error *error);

/* Opens a regular file below the configured root without following symlinks. */
int vr_storage_open_file(const char *storage_root, const char *storage_key,
                         uint64_t *file_size, vr_error *error);
/* Creates each directory component below the configured root without following symlinks. */
bool vr_storage_create_directories(const char *storage_root, const char *storage_key,
                                   unsigned int mode, vr_error *error);
/* Safely attempts an atomic hard link into an already opened destination directory.
 * Returns 0 when linked, 1 when the destination already exists, and -1 on error. */
int vr_storage_link_file(const char *storage_root, const char *storage_key,
                         int destination_directory, const char *destination_name,
                         vr_error *error);
bool vr_storage_file_sha256(const char *storage_root, const char *storage_key,
                            char hex_digest[65], uint64_t *file_size,
                            vr_error *error);
/* Hash an already opened regular file without changing its offset. */
typedef bool (*vr_storage_digest_guard)(void *context, vr_error *error);
bool vr_storage_fd_sha256_controlled(int descriptor, char hex_digest[65], uint64_t *file_size,
    vr_storage_digest_guard guard, void *guard_context, vr_error *error);
bool vr_storage_fd_sha256(int descriptor, char hex_digest[65], uint64_t *file_size,
                         vr_error *error);
/* Atomically replaces a regular file below the configured root. */
bool vr_storage_write_atomic(const char *storage_root, const char *storage_key,
                             const char *contents, size_t contents_length,
                             vr_error *error);
/* Append one record of up to 512 bytes to an existing, single-link regular
 * file. The caller serializes writers and protects immutable storage records. */
bool vr_storage_append_log(const char *storage_root, const char *storage_key,
                           const char *record, size_t length, vr_error *error);
/* Creates a new regular file atomically without replacing any existing name.
 * Retains a pinned parent directory and inode identity for rollback before DB
 * commit. Finish always releases handle; keep=true never unlinks. */
typedef struct vr_storage_new_file vr_storage_new_file;
bool vr_storage_install_new(const char *storage_root,const char *storage_key,
                            const char *contents,size_t contents_length,
                            vr_storage_new_file **installed,vr_error *error);
/* Only an attempt-owned newly installed inode with its pinned archive FD.
 * Prefix and append are each bounded to 128 bytes; no replacement, adoption
 * of a preexisting path, repeat append, or destructive finish after an
 * attempted append (even when the write reports an error). */
bool vr_storage_new_file_append_owned(vr_storage_new_file *installed,int archive_fd,
    const char *prefix,size_t prefix_n,const char *suffix,size_t suffix_n,
    vr_storage_digest_guard guard,void *guard_context,vr_error *error);
bool vr_storage_new_file_finish(vr_storage_new_file *installed,bool keep,vr_error *error);

/* Incremental no-replace writer under the same trusted-directory invariant.
 * begin pins parent/inode, write is synchronous (worker-only), publish or
 * abort consumes writer. publish returns installed handle plus optional
 * read-only archive fd. Abort only unlinks the owned temporary/final inode;
 * empty generated directories may remain, never recursively delete. */
typedef struct vr_storage_new_stream vr_storage_new_stream;
bool vr_storage_new_stream_begin(const char *storage_root,const char *storage_key,
                                  vr_storage_new_stream **out,vr_error *error);
bool vr_storage_new_stream_write(vr_storage_new_stream *writer,const char *data,size_t length,vr_error *error);
/* Borrow the attempt inode for a synchronous encoder. The writer owns the FD. */
int vr_storage_new_stream_fd(const vr_storage_new_stream *writer);
/* Set a new destination leaf in the already pinned directory. */
bool vr_storage_new_stream_name(vr_storage_new_stream *writer,const char *name,vr_error *error);
bool vr_storage_new_stream_sync(vr_storage_new_stream *writer,vr_error *error);
bool vr_storage_new_stream_abort(vr_storage_new_stream **writer,vr_error *error);
bool vr_storage_new_stream_publish(vr_storage_new_stream **writer,vr_storage_new_file **installed,
                                   int *archive_fd,vr_error *error);
#endif
