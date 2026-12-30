#define _GNU_SOURCE

#include "videoroll/storage.h"

#include <openssl/evp.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define VR_STORAGE_KEY_LIMIT 1024U

static atomic_uint_fast64_t storage_temp_sequence = ATOMIC_VAR_INIT(1U);

static bool storage_component_is_symlink(int directory, const char *name) {
    struct stat status;
    return fstatat(directory, name, &status, AT_SYMLINK_NOFOLLOW) == 0 &&
           S_ISLNK(status.st_mode);
}

static void set_storage_open_error(vr_error *error, int directory,
                                   const char *name, int cause,
                                   const char *unavailable_message) {
    if (cause == ENOENT) {
        vr_error_set_io(error,VR_ERROR_NOT_FOUND,cause,unavailable_message);
    } else if ((cause == ELOOP || cause == ENOTDIR) &&
               storage_component_is_symlink(directory, name)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "symbolic link in storage path");
    } else {
        vr_error_set_io(error,VR_ERROR_INTERNAL,cause,unavailable_message);
    }
}

static bool decode_utf8(const unsigned char *text, size_t remaining,
                        size_t *width, uint32_t *codepoint) {
    unsigned char first;
    size_t needed;
    uint32_t value;
    size_t index;
    if (remaining == 0U) return false;
    first = text[0];
    if (first < 0x80U) {
        *width = 1U;
        *codepoint = first;
        return true;
    }
    if (first >= 0xC2U && first <= 0xDFU) {
        needed = 2U;
        value = (uint32_t)(first & 0x1FU);
    } else if (first >= 0xE0U && first <= 0xEFU) {
        needed = 3U;
        value = (uint32_t)(first & 0x0FU);
    } else if (first >= 0xF0U && first <= 0xF4U) {
        needed = 4U;
        value = (uint32_t)(first & 0x07U);
    } else {
        return false;
    }
    if (remaining < needed) return false;
    for (index = 1U; index < needed; ++index) {
        if ((text[index] & 0xC0U) != 0x80U) return false;
        value = (value << 6U) | (uint32_t)(text[index] & 0x3FU);
    }
    if ((needed == 3U && value < 0x800U) ||
        (needed == 4U && value < 0x10000U) ||
        (value >= 0xD800U && value <= 0xDFFFU) || value > 0x10FFFFU) {
        return false;
    }
    *width = needed;
    *codepoint = value;
    return true;
}

bool vr_storage_key_valid(const char *key, size_t key_length) {
    size_t cursor = 0U;
    if (key == NULL || key_length == 0U || key_length > VR_STORAGE_KEY_LIMIT ||
        memchr(key, '\\', key_length) != NULL) return false;
    for (cursor = 0U; cursor < key_length;) {
        size_t width = 0U;
        uint32_t codepoint = 0U;
        if (!decode_utf8((const unsigned char *)key + cursor, key_length - cursor,
                         &width, &codepoint) || codepoint < 0x20U ||
            (codepoint >= 0x7FU && codepoint <= 0x9FU)) {
            return false;
        }
        cursor += width;
    }
    for (cursor = 0U; cursor <= key_length;) {
        size_t end = cursor;
        while (end < key_length && key[end] != '/') ++end;
        if (end == cursor || (end - cursor == 1U && key[cursor] == '.') ||
            (end - cursor == 2U && key[cursor] == '.' && key[cursor + 1U] == '.'))
            return false;
        cursor = end + 1U;
    }
    return true;
}

static int open_storage_key(const char *storage_root, const char *key,
                            size_t key_length, int flags, vr_error *error) {
    char path[VR_STORAGE_KEY_LIMIT + 1U];
    size_t cursor = 0U;
    int directory;
    if (storage_root == NULL || storage_root[0] == '\0' ||
        !vr_storage_key_valid(key, key_length)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid storage key");
        return -1;
    }
    memcpy(path, key, key_length);
    path[key_length] = '\0';
    directory = open(storage_root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (directory < 0) {
        vr_error_set_io(error,VR_ERROR_INTERNAL,errno,"storage root is unavailable");
        return -1;
    }
    cursor = 0U;
    while (cursor < key_length) {
        size_t end = cursor;
        int next;
        while (end < key_length && path[end] != '/') ++end;
        if (end == key_length) {
            next = openat(directory, path + cursor,
                          flags | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
            if (next < 0) {
                const int cause = errno;
                set_storage_open_error(error, directory, path + cursor, cause,
                                       "storage file is unavailable");
            }
            (void)close(directory);
            return next;
        }
        path[end] = '\0';
        next = openat(directory, path + cursor,
                      O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (next < 0) {
            const int cause = errno;
            set_storage_open_error(error, directory, path + cursor, cause,
                                   "storage path is unavailable");
            (void)close(directory);
            return -1;
        }
        (void)close(directory);
        directory = next;
        cursor = end + 1U;
    }
    (void)close(directory);
    vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid storage key");
    return -1;
}

bool vr_storage_probe_leaf(const char *root,const char *key,
    bool *exists,bool *regular,bool *nonempty,vr_error *error) {
    size_t n=key?strlen(key):0U;char path[VR_STORAGE_KEY_LIMIT+1U];
    if (!exists || !regular || !nonempty || !root || !root[0] ||
        !vr_storage_key_valid(key,n)) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid storage key");return false;
    }
    *exists=*regular=*nonempty=false;
    memcpy(path,key,n+1U);
    int dir=open(root,O_PATH|O_DIRECTORY|O_CLOEXEC);
    if (dir<0) {vr_error_set_io(error,VR_ERROR_INTERNAL,errno,"storage root is unavailable");return false;}
    char *part=path;
    for (;;) {
        char *slash=strchr(part,'/');if (slash) *slash='\0';
        int fd=openat(dir,part,O_PATH|O_NOFOLLOW|O_CLOEXEC);
        const int cause=errno;(void)close(dir);
        if (fd<0) {
            if (cause==ENOENT) {vr_error_clear(error);return true;}
            vr_error_set_io(error,VR_ERROR_INTERNAL,cause,"storage path is unavailable");return false;
        }
        struct stat st;
        if (fstat(fd,&st)!=0) {
            const int failure=errno;(void)close(fd);
            vr_error_set_io(error,VR_ERROR_INTERNAL,failure,"storage path is unavailable");return false;
        }
        if (S_ISLNK(st.st_mode)) {
            (void)close(fd);vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"symbolic link in storage path");return false;
        }
        if (!slash) {
            (void)close(fd);*exists=true;*regular=S_ISREG(st.st_mode);
            *nonempty=*regular && st.st_size>0;vr_error_clear(error);return true;
        }
        if (!S_ISDIR(st.st_mode)) {
            (void)close(fd);vr_error_set(error,VR_ERROR_INTERNAL,"storage path is unavailable");return false;
        }
        dir=fd;part=slash+1;
    }
}

int vr_storage_open_file(const char *storage_root, const char *storage_key,
                         uint64_t *file_size, vr_error *error) {
    struct stat status;
    int descriptor;
    if (file_size == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid storage file arguments");
        return -1;
    }
    *file_size = 0U;
    descriptor = open_storage_key(storage_root, storage_key,
                                  storage_key == NULL ? 0U : strlen(storage_key), O_RDONLY, error);
    if (descriptor < 0) return -1;
    if (fstat(descriptor,&status)!=0) {
        const int cause=errno;
        (void)close(descriptor);
        vr_error_set_io(error,VR_ERROR_INTERNAL,cause,"storage file is unavailable");
        return -1;
    }
    if (!S_ISREG(status.st_mode) || status.st_size<0) {
        (void)close(descriptor);
        vr_error_set(error,VR_ERROR_INTERNAL,"storage file is unavailable");
        return -1;
    }
    *file_size = (uint64_t)status.st_size;
    vr_error_clear(error);
    return descriptor;
}

bool vr_storage_append_log(const char *root,const char *key,const char *record,
    size_t length,vr_error *error){
    if(!record||length==0U||length>512U){
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid storage log record");return false;
    }
    int pin=open_storage_key(root,key,key?strlen(key):0U,O_PATH,error);
    if(pin<0)return false;
    int fd=-1,cause=0;
    bool ok=false;
    struct stat st,before;
    if(fstat(pin,&before)!=0){cause=errno;goto done;}
    if(!S_ISREG(before.st_mode)||before.st_nlink!=1)goto done;
    /* Reopen the verified inode without opening device, FIFO, or link data. */
    char path[64];
    snprintf(path,sizeof(path),"/proc/self/fd/%d",pin);
    fd=open(path,O_WRONLY|O_APPEND|O_CLOEXEC|O_NONBLOCK);
    if(fd<0||fstat(fd,&st)!=0){cause=errno;goto done;}
    if(!S_ISREG(st.st_mode)||st.st_dev!=before.st_dev||st.st_ino!=before.st_ino||st.st_nlink!=1)goto done;
    ssize_t n;
    do {n=write(fd,record,length);}while(n<0&&errno==EINTR);
    if(n<0||(size_t)n!=length){cause=n<0?errno:EIO;goto done;}
    ok=true;
done:
    if(fd>=0&&close(fd)!=0&&ok){cause=errno;ok=false;}
    (void)close(pin);
    if(ok)vr_error_clear(error);
    else if(cause)vr_error_set_io(error,VR_ERROR_INTERNAL,cause,"storage log append failed");
    else vr_error_set(error,VR_ERROR_CONFLICT,"invalid storage log inode");
    return ok;
}

bool vr_storage_create_directories(const char *storage_root, const char *storage_key,
                                   unsigned int mode, vr_error *error) {
    char path[VR_STORAGE_KEY_LIMIT + 1U];
    size_t key_length;
    size_t cursor = 0U;
    int directory;
    if (storage_root == NULL || storage_root[0] == '\0' || storage_key == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                     "invalid storage directory arguments");
        return false;
    }
    key_length = strlen(storage_key);
    if (!vr_storage_key_valid(storage_key, key_length)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid storage key");
        return false;
    }
    memcpy(path, storage_key, key_length + 1U);
    directory = open(storage_root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (directory < 0) {
        vr_error_set_io(error,VR_ERROR_INTERNAL,errno,"storage root is unavailable");
        return false;
    }
    while (cursor < key_length) {
        size_t end = cursor;
        int next;
        while (end < key_length && path[end] != '/') ++end;
        path[end] = '\0';
        if (mkdirat(directory, path + cursor, (mode_t)(mode & 0777U)) != 0 &&
            errno != EEXIST) {
            const int cause = errno;
            (void)close(directory);
            vr_error_set_io(error,cause==EACCES||cause==EROFS?VR_ERROR_UNAVAILABLE:VR_ERROR_INTERNAL,
                            cause,"storage directory could not be created");
            return false;
        }
        next = openat(directory, path + cursor,
                      O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (next < 0) {
            const int cause = errno;
            const bool symlink = (cause == ELOOP || cause == ENOTDIR) &&
                storage_component_is_symlink(directory, path + cursor);
            (void)close(directory);
            if (symlink) vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"symbolic link in storage path");
            else vr_error_set_io(error,VR_ERROR_INTERNAL,cause,"storage directory is unavailable");
            return false;
        }
        (void)close(directory);
        directory = next;
        cursor = end + 1U;
    }
    (void)close(directory);
    vr_error_clear(error);
    return true;
}

int vr_storage_link_file(const char *storage_root, const char *storage_key,
                         int destination_directory, const char *destination_name,
                         vr_error *error) {
    char path[VR_STORAGE_KEY_LIMIT + 1U];
    size_t key_length;
    size_t cursor = 0U;
    int source_directory = -1;
    int linked = -1;
    struct stat status;
    if (storage_root == NULL || storage_root[0] == '\0' || storage_key == NULL ||
        destination_directory < 0 || destination_name == NULL ||
        destination_name[0] == '\0' || strchr(destination_name, '/') != NULL ||
        strchr(destination_name, '\\') != NULL || strcmp(destination_name, ".") == 0 ||
        strcmp(destination_name, "..") == 0) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid storage link arguments");
        return -1;
    }
    key_length = strlen(storage_key);
    if (!vr_storage_key_valid(storage_key, key_length)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid storage key");
        return -1;
    }
    memcpy(path, storage_key, key_length + 1U);
    source_directory = open(storage_root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (source_directory < 0) {
        vr_error_set(error, errno == ELOOP ? VR_ERROR_INVALID_ARGUMENT : VR_ERROR_INTERNAL,
                     errno == ELOOP ? "symbolic link in storage path" :
                                      "storage root is unavailable");
        return -1;
    }
    while (cursor < key_length) {
        size_t end = cursor;
        int next;
        while (end < key_length && path[end] != '/') ++end;
        if (end == key_length) {
            if (fstatat(source_directory, path + cursor, &status,
                        AT_SYMLINK_NOFOLLOW) != 0) {
                const int cause = errno;
                set_storage_open_error(error, source_directory, path + cursor, cause,
                                       "storage file is unavailable");
                goto done;
            }
            if (!S_ISREG(status.st_mode)) {
                vr_error_set(error, VR_ERROR_INVALID_ARGUMENT,
                             "storage file is not regular");
                goto done;
            }
            if (linkat(source_directory, path + cursor,
                       destination_directory, destination_name, 0) == 0) {
                linked = 0;
            } else if (errno == EEXIST) {
                linked = 1;
            } else {
                vr_error_set(error, VR_ERROR_UNAVAILABLE,
                             "storage file could not be hardlinked");
            }
            goto done;
        }
        path[end] = '\0';
        next = openat(source_directory, path + cursor,
                      O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (next < 0) {
            const int cause = errno;
            set_storage_open_error(error, source_directory, path + cursor, cause,
                                   "storage path is unavailable");
            goto done;
        }
        (void)close(source_directory);
        source_directory = next;
        cursor = end + 1U;
    }
done:
    if (source_directory >= 0) (void)close(source_directory);
    if (linked >= 0) vr_error_clear(error);
    return linked;
}

bool vr_storage_fd_sha256_controlled(int descriptor, char hex_digest[65], uint64_t *file_size,
    vr_storage_digest_guard guard, void *guard_context, vr_error *error) {
    static const char digits[] = "0123456789abcdef";
    unsigned char buffer[1024U * 1024U];
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int digest_length = 0U;
    EVP_MD_CTX *context = NULL;
    uint64_t total = 0U;
    off_t offset = 0;
    bool succeeded = false, interrupted = false;
    int io_error=0;
    if (descriptor < 0 || hex_digest == NULL || file_size == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid storage digest arguments");
        return false;
    }
    memset(hex_digest, 0, 65U);
    context = EVP_MD_CTX_new();
    if (context == NULL || EVP_DigestInit_ex(context, EVP_sha256(), NULL) != 1) goto done;
    for (;;) {
        if (guard && !guard(guard_context, error)) { interrupted = true; goto done; }
        ssize_t count = pread(descriptor, buffer, sizeof(buffer), offset);
        if (count < 0 && errno == EINTR) continue;
        if (count<0) {io_error=errno;goto done;}
        if ((uint64_t)count > (uint64_t)INT64_MAX - total) goto done;
        if (count == 0) break;
        if (EVP_DigestUpdate(context, buffer, (size_t)count) != 1) goto done;
        total += (uint64_t)count;
        offset = (off_t)total;
    }
    if (EVP_DigestFinal_ex(context, digest, &digest_length) != 1 || digest_length != 32U)
        goto done;
    for (size_t index = 0U; index < 32U; ++index) {
        hex_digest[index * 2U] = digits[digest[index] >> 4U];
        hex_digest[index * 2U + 1U] = digits[digest[index] & 15U];
    }
    *file_size = total;
    succeeded = true;
done:
    EVP_MD_CTX_free(context);
    OPENSSL_cleanse(buffer, sizeof(buffer));
    OPENSSL_cleanse(digest, sizeof(digest));
    if (!succeeded) {
        if (!interrupted) {
            if (io_error) vr_error_set_io(error,VR_ERROR_INTERNAL,io_error,"unable to hash storage file");
            else vr_error_set(error,VR_ERROR_INTERNAL,"unable to hash storage file");
        }
        return false;
    }
    vr_error_clear(error);
    return true;
}

bool vr_storage_fd_sha256(int descriptor, char hex_digest[65], uint64_t *file_size,
                         vr_error *error) {
    return vr_storage_fd_sha256_controlled(descriptor, hex_digest, file_size, NULL, NULL, error);
}

bool vr_storage_file_sha256(const char *storage_root, const char *storage_key,
                            char hex_digest[65], uint64_t *file_size,
                            vr_error *error) {
    uint64_t opened_size;
    int descriptor = vr_storage_open_file(storage_root, storage_key, &opened_size, error);
    if (descriptor < 0) return false;
    bool okay = vr_storage_fd_sha256(descriptor, hex_digest, file_size, error);
    (void)close(descriptor);
    return okay;
}

bool vr_storage_read_file(const char *storage_root, const char *storage_key,
                          size_t max_bytes, char **contents,
                          size_t *contents_length, vr_error *error) {
    struct stat status;
    unsigned char extra;
    char *buffer;
    size_t offset = 0U;
    int descriptor;

    if (contents == NULL || contents_length == NULL || max_bytes == 0U) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid storage read arguments");
        return false;
    }
    *contents = NULL;
    *contents_length = 0U;
    vr_error_clear(error);
    if (storage_key == NULL) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid storage key");
        return false;
    }
    descriptor = open_storage_key(storage_root, storage_key, strlen(storage_key), O_RDONLY, error);
    if (descriptor < 0) return false;
    if (fstat(descriptor,&status)!=0) {
        const int cause=errno;
        (void)close(descriptor);
        vr_error_set_io(error,VR_ERROR_INTERNAL,cause,"unable to inspect storage file");
        return false;
    }
    if (!S_ISREG(status.st_mode)) {
        (void)close(descriptor);
        vr_error_set(error, VR_ERROR_INTERNAL, "storage file is not regular");
        return false;
    }
    if (status.st_size < 0 || (uintmax_t)status.st_size > (uintmax_t)max_bytes) {
        (void)close(descriptor);
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "storage file exceeds the read budget");
        return false;
    }
    buffer = malloc((size_t)status.st_size + 1U);
    if (buffer == NULL) {
        (void)close(descriptor);
        vr_error_set(error, VR_ERROR_OUT_OF_MEMORY, "unable to allocate storage read buffer");
        return false;
    }
    int io_error=0;
    while (offset < (size_t)status.st_size) {
        const ssize_t count = read(descriptor, buffer + offset, (size_t)status.st_size - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count<0) {io_error=errno;break;}
        if (count==0) break;
        offset += (size_t)count;
    }
    if (offset == (size_t)status.st_size) {
        ssize_t count;
        do {
            count = read(descriptor, &extra, 1U);
        } while (count < 0 && errno == EINTR);
        if (count<0) io_error=errno;
        if (count != 0) offset = 0U;
    }
    (void)close(descriptor);
    if (io_error || offset != (size_t)status.st_size || offset > max_bytes) {
        free(buffer);
        if (io_error) vr_error_set_io(error,VR_ERROR_INTERNAL,io_error,"unable to read storage file");
        else vr_error_set(error,VR_ERROR_INTERNAL,"storage file changed during read");
        return false;
    }
    buffer[offset] = '\0';
    *contents = buffer;
    *contents_length = offset;
    return true;
}

struct vr_storage_new_file {
    int directory;
    dev_t device;
    ino_t inode;
    bool append_attempted;
    char name[VR_STORAGE_KEY_LIMIT+1U];
};

static bool same_installed_file(const vr_storage_new_file *file) {
    struct stat current;
    return fstatat(file->directory,file->name,&current,AT_SYMLINK_NOFOLLOW)==0 &&
        S_ISREG(current.st_mode) && current.st_dev==file->device && current.st_ino==file->inode;
}

/* Bounded append to an inode created by this attempt, never a path-only
 * mutable file. Failure may leave an appended prefix; there is deliberately
 * no truncation, unlink, or retry after an attempted write. */
bool vr_storage_new_file_append_owned(vr_storage_new_file *file,int archive_fd,
    const char *prefix,size_t prefix_n,const char *suffix,size_t suffix_n,
    vr_storage_digest_guard guard,void *guard_context,vr_error *error) {
    if(!file||file->append_attempted||archive_fd<0||!prefix||!suffix||!guard||prefix_n==0U||prefix_n>128U||
       suffix_n==0U||suffix_n>128U) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid owned append");return false;
    }
    int fd=-1;bool okay=false;struct stat a,b;char data[256];ssize_t n;
    if(!same_installed_file(file)||fstat(archive_fd,&a)!=0||!S_ISREG(a.st_mode)||
       a.st_dev!=file->device||a.st_ino!=file->inode||a.st_nlink!=1||
       a.st_size<0||(uint64_t)a.st_size!=prefix_n)goto conflict;
    fd=openat(file->directory,file->name,O_RDWR|O_APPEND|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC);
    if(fd<0)goto io;
    if(fstat(fd,&b)!=0||!S_ISREG(b.st_mode)||b.st_dev!=file->device||
       b.st_ino!=file->inode||b.st_nlink!=1||b.st_size!=a.st_size)goto conflict;
    do {n=pread(fd,data,prefix_n,0);}while(n<0&&errno==EINTR);
    if(n<0)goto io;
    if((size_t)n!=prefix_n||memcmp(data,prefix,prefix_n)||!same_installed_file(file))goto conflict;
    if(!guard(guard_context,error))goto done;
    if(fstat(fd,&b)!=0||b.st_dev!=a.st_dev||b.st_ino!=a.st_ino||b.st_nlink!=1||
       b.st_size!=a.st_size||b.st_mtim.tv_sec!=a.st_mtim.tv_sec||
       b.st_mtim.tv_nsec!=a.st_mtim.tv_nsec||b.st_ctim.tv_sec!=a.st_ctim.tv_sec||
       b.st_ctim.tv_nsec!=a.st_ctim.tv_nsec||!same_installed_file(file))goto conflict;
    /* A single bounded O_APPEND write; do not retry a short write.
     * Even a later caller cannot roll back this inode destructively. */
    file->append_attempted=true;
    do {n=write(fd,suffix,suffix_n);}while(n<0&&errno==EINTR);
    if(n<0||(size_t)n!=suffix_n||fsync(fd)!=0)goto io;
    const size_t total=prefix_n+suffix_n;
    if(fstat(fd,&b)!=0||!S_ISREG(b.st_mode)||b.st_dev!=file->device||
       b.st_ino!=file->inode||b.st_nlink!=1||b.st_size<0||
       (uint64_t)b.st_size!=total||!same_installed_file(file))goto conflict;
    if(fstat(archive_fd,&a)!=0||a.st_dev!=b.st_dev||a.st_ino!=b.st_ino||
       a.st_nlink!=1||a.st_size!=b.st_size)goto conflict;
    do {n=pread(fd,data,total,0);}while(n<0&&errno==EINTR);
    if(n<0)goto io;
    if((size_t)n!=total||memcmp(data,prefix,prefix_n)||
       memcmp(data+prefix_n,suffix,suffix_n)||!same_installed_file(file))goto conflict;
    if(close(fd)!=0){fd=-1;goto io;}fd=-1;
    vr_error_clear(error);okay=true;goto done;
conflict:
    vr_error_set(error,VR_ERROR_CONFLICT,"owned append inode or bytes changed");goto done;
io:
    vr_error_set(error,VR_ERROR_INTERNAL,"owned append unavailable");
done:
    if(fd>=0)(void)close(fd);
    return okay;
}

bool vr_storage_new_file_finish(vr_storage_new_file *file,bool keep,vr_error *error) {
    vr_error_clear(error);
    if (file==NULL) return true;
    const bool retained_after_append=!keep&&file->append_attempted;
    bool okay=!retained_after_append;
    if (!keep&&!retained_after_append) {
        if (same_installed_file(file)) {
            if (unlinkat(file->directory,file->name,0)!=0 || fsync(file->directory)!=0) okay=false;
        } else {
            /* Missing/replaced destination: never remove a different inode. */
            struct stat unused;
            if (fstatat(file->directory,file->name,&unused,AT_SYMLINK_NOFOLLOW)==0 || errno!=ENOENT) okay=false;
        }
    }
    (void)close(file->directory);free(file);
    if (!okay) vr_error_set(error,VR_ERROR_INTERNAL,
        retained_after_append?"owned append bytes retained":"new storage file rollback unavailable");
    return okay;
}


struct vr_storage_new_stream {
    vr_storage_new_file *file;
    int fd;
    char temp[96];
    bool temp_created,published,failed,identity_known;
};
static bool stream_same_temp(const vr_storage_new_stream *s){
    struct stat current;
    return s->identity_known&&fstatat(s->file->directory,s->temp,&current,AT_SYMLINK_NOFOLLOW)==0&&
        S_ISREG(current.st_mode)&&current.st_dev==s->file->device&&current.st_ino==s->file->inode;
}
static bool stream_dispose(vr_storage_new_stream *s,bool keep,vr_error *error){
    if(!s)return true;
    bool okay=true,changed=false;
    if(s->fd>=0&&(close(s->fd)!=0))okay=false;
    if(s->temp_created){
        if(stream_same_temp(s)){
            if(unlinkat(s->file->directory,s->temp,0)!=0)okay=false;else changed=true;
        }else{
            struct stat current;
            if(fstatat(s->file->directory,s->temp,&current,AT_SYMLINK_NOFOLLOW)==0||errno!=ENOENT)okay=false;
        }
    }
    if(s->published&&!keep){
        if(same_installed_file(s->file)){
            if(unlinkat(s->file->directory,s->file->name,0)!=0)okay=false;else changed=true;
        }else{
            struct stat current;
            if(fstatat(s->file->directory,s->file->name,&current,AT_SYMLINK_NOFOLLOW)==0||errno!=ENOENT)okay=false;
        }
    }
    if(changed&&fsync(s->file->directory)!=0)okay=false;
    if(s->file){if(s->file->directory>=0)(void)close(s->file->directory);free(s->file);}
    free(s);
    if(!okay)vr_error_set(error,VR_ERROR_INTERNAL,"new storage stream rollback unavailable");
    return okay;
}
bool vr_storage_new_stream_begin(const char *storage_root,const char *storage_key,
                                  vr_storage_new_stream **out,vr_error *error){
    vr_error_clear(error);if(out)*out=NULL;
    if(!out||!storage_root||!storage_key||!vr_storage_key_valid(storage_key,strlen(storage_key))){
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid storage key");return false;
    }
    vr_storage_new_stream *s=calloc(1,sizeof(*s));if(!s)goto oom;
    s->fd=-1;s->file=calloc(1,sizeof(*s->file));if(!s->file){free(s);goto oom;}
    s->file->directory=-1;
    char path[VR_STORAGE_KEY_LIMIT+1U];size_t length=strlen(storage_key),cursor=0;
    memcpy(path,storage_key,length+1U);
    s->file->directory=open(storage_root,O_RDONLY|O_DIRECTORY|O_CLOEXEC);
    if(s->file->directory<0)goto io;
    while(cursor<length){
        char *slash=strchr(path+cursor,'/');if(!slash)break;*slash=0;
        int next=openat(s->file->directory,path+cursor,O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
        if(next<0&&errno==ENOENT){
            if(mkdirat(s->file->directory,path+cursor,S_IRWXU)!=0&&errno!=EEXIST)goto io;
            if(fsync(s->file->directory)!=0)goto io;
            next=openat(s->file->directory,path+cursor,O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
        }
        if(next<0){
            if(storage_component_is_symlink(s->file->directory,path+cursor)){
                vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"symbolic link in storage path");goto fail;
            }
            goto io;
        }
        (void)close(s->file->directory);s->file->directory=next;cursor=(size_t)(slash-path)+1U;
    }
    memcpy(s->file->name,path+cursor,length-cursor+1U);
    for(unsigned int attempt=0;attempt<32U;++attempt){
        uint64_t seq=atomic_fetch_add_explicit(&storage_temp_sequence,1U,memory_order_relaxed);
        int n=snprintf(s->temp,sizeof(s->temp),".vr-new-%ld-%llu",(long)getpid(),(unsigned long long)seq);
        if(n<0||(size_t)n>=sizeof(s->temp))goto io;
        s->fd=openat(s->file->directory,s->temp,O_RDWR|O_CREAT|O_EXCL|O_CLOEXEC|O_NOFOLLOW,S_IRUSR|S_IWUSR);
        if(s->fd>=0){s->temp_created=true;break;}
        if(errno!=EEXIST)goto io;
    }
    if(s->fd<0)goto io;
    struct stat identity;
    if(fstat(s->fd,&identity)!=0||!S_ISREG(identity.st_mode))goto io;
    s->file->device=identity.st_dev;s->file->inode=identity.st_ino;s->identity_known=true;
    *out=s;return true;
io:
    vr_error_set(error,VR_ERROR_INTERNAL,"new storage file unavailable");
fail:
    (void)stream_dispose(s,false,NULL);return false;
oom:
    vr_error_set(error,VR_ERROR_OUT_OF_MEMORY,"new storage stream allocation failed");return false;
}
bool vr_storage_new_stream_write(vr_storage_new_stream *s,const char *data,size_t length,vr_error *error){
    if(!s||s->failed||s->fd<0||(!data&&length)){
        if(s)s->failed=true;
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid new storage stream");return false;
    }
    size_t at=0;
    while(at<length){
        ssize_t n=write(s->fd,data+at,length-at);
        if(n<0&&errno==EINTR)continue;
        if(n<=0){s->failed=true;vr_error_set(error,VR_ERROR_INTERNAL,"new storage file unavailable");return false;}
        at+=(size_t)n;
    }
    return true;
}
bool vr_storage_new_stream_abort(vr_storage_new_stream **writer,vr_error *error){
    vr_error_clear(error);
    if(!writer||!*writer)return true;
    vr_storage_new_stream *s=*writer;*writer=NULL;return stream_dispose(s,false,error);
}
int vr_storage_new_stream_fd(const vr_storage_new_stream *s){
    return s&&!s->failed?s->fd:-1;
}
bool vr_storage_new_stream_name(vr_storage_new_stream *s,const char *name,vr_error *error){
    size_t n=name?strlen(name):0U;
    if(!s||s->failed||!n||n>=sizeof(s->file->name)||strchr(name,'/')||
       !vr_storage_key_valid(name,n)||!strcmp(name,s->temp)) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid storage stream destination name");
        return false;
    }
    memcpy(s->file->name,name,n+1U);
    return true;
}
bool vr_storage_new_stream_sync(vr_storage_new_stream *s,vr_error *error){
    if(s&&!s->failed&&s->fd>=0&&fsync(s->fd)==0)return true;
    if(s)s->failed=true;
    vr_error_set(error,VR_ERROR_INTERNAL,"cannot sync private storage file");return false;
}
bool vr_storage_new_stream_publish(vr_storage_new_stream **writer,vr_storage_new_file **installed,
                                   int *archive_fd,vr_error *error){
    if(installed)*installed=NULL;
    if(archive_fd)*archive_fd=-1;
    if(!writer||!*writer||!installed){
        (void)vr_storage_new_stream_abort(writer,NULL);
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid new storage stream publish");return false;
    }
    vr_storage_new_stream *s=*writer;*writer=NULL;int reader=-1;
    struct stat identity;
    if(s->failed||fsync(s->fd)!=0||fstat(s->fd,&identity)!=0||!S_ISREG(identity.st_mode)||
       identity.st_dev!=s->file->device||identity.st_ino!=s->file->inode||!stream_same_temp(s))goto io;
    if(linkat(s->file->directory,s->temp,s->file->directory,s->file->name,0)!=0){
        if(errno==EEXIST){vr_error_set(error,VR_ERROR_CONFLICT,"new storage file already exists");goto done;}
        goto io;
    }
    s->published=true;
    if(!same_installed_file(s->file)||unlinkat(s->file->directory,s->temp,0)!=0)goto io;
    s->temp_created=false;
    if(archive_fd){
        struct stat read_identity;
        reader=openat(s->file->directory,s->file->name,O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
        if(reader<0||fstat(reader,&read_identity)!=0||!S_ISREG(read_identity.st_mode)||
           read_identity.st_dev!=s->file->device||read_identity.st_ino!=s->file->inode)goto io;
    }
    if(close(s->fd)!=0){s->fd=-1;goto io;}s->fd=-1;
    if(fsync(s->file->directory)!=0)goto io;
    *installed=s->file;s->file=NULL;
    if(archive_fd){*archive_fd=reader;reader=-1;}
    vr_error_clear(error);
    free(s);return true;
io:
    vr_error_set(error,VR_ERROR_INTERNAL,"new storage file unavailable");
done:
    if(reader>=0)(void)close(reader);
    (void)stream_dispose(s,false,NULL);
    return false;
}
bool vr_storage_install_new(const char *storage_root,const char *storage_key,
                            const char *contents,size_t contents_length,
                            vr_storage_new_file **installed,vr_error *error){
    if(installed)*installed=NULL;
    if(!installed||(!contents&&contents_length)){
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid storage key");return false;
    }
    vr_storage_new_stream *writer=NULL;
    if(!vr_storage_new_stream_begin(storage_root,storage_key,&writer,error))return false;
    if(!vr_storage_new_stream_write(writer,contents,contents_length,error)){
        (void)vr_storage_new_stream_abort(&writer,NULL);return false;
    }
    return vr_storage_new_stream_publish(&writer,installed,NULL,error);
}



bool vr_storage_write_atomic(const char *storage_root, const char *storage_key,
                             const char *contents, size_t contents_length,
                             vr_error *error) {
    char path[VR_STORAGE_KEY_LIMIT + 1U];
    char temporary[96] = {0};
    size_t key_length;
    size_t cursor = 0U;
    size_t written = 0U;
    unsigned int attempt;
    int directory = -1;
    int descriptor = -1;
    bool okay = false;
    bool temporary_created = false;
    if (storage_root == NULL || storage_root[0] == '\0' || storage_key == NULL ||
        (contents_length != 0U && contents == NULL)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid storage write arguments");
        return false;
    }
    key_length = strlen(storage_key);
    if (!vr_storage_key_valid(storage_key, key_length)) {
        vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "invalid storage key");
        return false;
    }
    memcpy(path, storage_key, key_length + 1U);
    directory = open(storage_root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (directory < 0) {
        vr_error_set_io(error,VR_ERROR_INTERNAL,errno,"storage root is unavailable");
        return false;
    }
    while (cursor < key_length) {
        size_t end = cursor;
        int next;
        while (end < key_length && path[end] != '/') ++end;
        if (end == key_length) break;
        path[end] = '\0';
        next = openat(directory, path + cursor,
                      O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (next < 0 && errno == ENOENT) {
            if (mkdirat(directory, path + cursor, S_IRWXU) != 0 && errno != EEXIST) {
                vr_error_set_io(error,VR_ERROR_INTERNAL,errno,"metadata directory is unavailable");
                goto done;
            }
            next = openat(directory, path + cursor,
                          O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        }
        if (next < 0) {
            const int cause = errno;
            const bool symlink = (cause == ELOOP || cause == ENOTDIR) &&
                storage_component_is_symlink(directory, path + cursor);
            if (symlink) vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"symbolic link in storage path");
            else vr_error_set_io(error,VR_ERROR_INTERNAL,cause,"metadata directory is unavailable");
            goto done;
        }
        close(directory);
        directory = next;
        cursor = end + 1U;
    }
    {
        struct stat existing;
        if (fstatat(directory, path + cursor, &existing, AT_SYMLINK_NOFOLLOW) == 0 &&
            S_ISLNK(existing.st_mode)) {
            vr_error_set(error, VR_ERROR_INVALID_ARGUMENT, "symbolic link in storage path");
            goto done;
        }
    }
    for (attempt = 0U; attempt < 32U; ++attempt) {
        const uint64_t sequence = atomic_fetch_add_explicit(&storage_temp_sequence, 1U,
                                                             memory_order_relaxed);
        const int length = snprintf(temporary, sizeof(temporary),
                                    ".vr-write-%ld-%llu", (long)getpid(),
                                    (unsigned long long)sequence);
        if (length < 0 || (size_t)length >= sizeof(temporary)) {
            vr_error_set(error, VR_ERROR_INTERNAL, "metadata temporary filename failed");
            goto done;
        }
        descriptor = openat(directory, temporary,
                            O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
                            S_IRUSR | S_IWUSR);
        if (descriptor >= 0) {
            temporary_created = true;
            break;
        }
        if (errno != EEXIST) {
            vr_error_set_io(error,VR_ERROR_INTERNAL,errno,"metadata temporary file unavailable");
            goto done;
        }
    }
    if (descriptor < 0) {
        vr_error_set(error, VR_ERROR_INTERNAL, "metadata temporary file collision");
        goto done;
    }
    while (written < contents_length) {
        const ssize_t amount = write(descriptor, contents + written,
                                     contents_length - written);
        if (amount > 0) {
            written += (size_t)amount;
        } else if (amount < 0 && errno == EINTR) {
            continue;
        } else {
            if (amount<0) vr_error_set_io(error,VR_ERROR_INTERNAL,errno,"metadata snapshot write failed");
            else vr_error_set(error,VR_ERROR_INTERNAL,"metadata snapshot write failed");
            goto done;
        }
    }
    if (fsync(descriptor) != 0) {
        vr_error_set_io(error,VR_ERROR_INTERNAL,errno,"metadata snapshot sync failed");
        goto done;
    }
    if (close(descriptor) != 0) {
        descriptor = -1;
        vr_error_set_io(error,VR_ERROR_INTERNAL,errno,"metadata snapshot close failed");
        goto done;
    }
    descriptor = -1;
    if (renameat(directory, temporary, directory, path + cursor) != 0 || fsync(directory) != 0) {
        vr_error_set_io(error,VR_ERROR_INTERNAL,errno,"metadata snapshot replace failed");
        goto done;
    }
    okay = true;
    vr_error_clear(error);
done:
    if (descriptor >= 0) (void)close(descriptor);
    if (!okay && temporary_created && directory >= 0)
        (void)unlinkat(directory, temporary, 0);
    if (directory >= 0) (void)close(directory);
    return okay;
}
