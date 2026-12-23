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
                            size_t key_length, vr_error *error) {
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
                          O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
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
                                  storage_key == NULL ? 0U : strlen(storage_key), error);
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
    descriptor = open_storage_key(storage_root, storage_key, strlen(storage_key), error);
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
    char name[VR_STORAGE_KEY_LIMIT+1U];
};

static bool same_installed_file(const vr_storage_new_file *file) {
    struct stat current;
    return fstatat(file->directory,file->name,&current,AT_SYMLINK_NOFOLLOW)==0 &&
        S_ISREG(current.st_mode) && current.st_dev==file->device && current.st_ino==file->inode;
}

bool vr_storage_new_file_finish(vr_storage_new_file *file,bool keep,vr_error *error) {
    vr_error_clear(error);
    if (file==NULL) return true;
    bool okay=true;
    if (!keep) {
        if (same_installed_file(file)) {
            if (unlinkat(file->directory,file->name,0)!=0 || fsync(file->directory)!=0) okay=false;
        } else {
            /* Missing/replaced destination: never remove a different inode. */
            struct stat unused;
            if (fstatat(file->directory,file->name,&unused,AT_SYMLINK_NOFOLLOW)==0 || errno!=ENOENT) okay=false;
        }
    }
    (void)close(file->directory);free(file);
    if (!okay) vr_error_set(error,VR_ERROR_INTERNAL,"new storage file rollback unavailable");
    return okay;
}

bool vr_storage_install_new(const char *storage_root,const char *storage_key,
                            const char *contents,size_t contents_length,
                            vr_storage_new_file **installed,vr_error *error) {
    if (installed!=NULL) *installed=NULL;
    if (installed==NULL || storage_root==NULL || storage_key==NULL ||
        (contents_length!=0U && contents==NULL) ||
        !vr_storage_key_valid(storage_key,strlen(storage_key))) {
        vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"invalid storage key");return false;
    }
    vr_storage_new_file *file=calloc(1U,sizeof(*file));
    if (file==NULL) {vr_error_set(error,VR_ERROR_OUT_OF_MEMORY,"new storage file allocation failed");return false;}
    file->directory=-1;
    char path[VR_STORAGE_KEY_LIMIT+1U],temp[96]={0};
    size_t length=strlen(storage_key),cursor=0U,written=0U;
    memcpy(path,storage_key,length+1U);
    int fd=-1;bool temp_created=false,published=false,okay=false;
    file->directory=open(storage_root,O_RDONLY|O_DIRECTORY|O_CLOEXEC);
    if (file->directory<0) goto io;
    while(cursor<length) {
        char *slash=strchr(path+cursor,'/');
        if (slash==NULL) break;
        *slash='\0';
        int next=openat(file->directory,path+cursor,O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
        if (next<0 && errno==ENOENT) {
            if (mkdirat(file->directory,path+cursor,S_IRWXU)!=0 && errno!=EEXIST) goto io;
            if (fsync(file->directory)!=0) goto io;
            next=openat(file->directory,path+cursor,O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
        }
        if (next<0) {
            if (storage_component_is_symlink(file->directory,path+cursor)) {
                vr_error_set(error,VR_ERROR_INVALID_ARGUMENT,"symbolic link in storage path");goto done;
            }
            goto io;
        }
        (void)close(file->directory);file->directory=next;cursor=(size_t)(slash-path)+1U;
    }
    memcpy(file->name,path+cursor,length-cursor+1U);
    for(unsigned int attempt=0U;attempt<32U;++attempt) {
        uint64_t seq=atomic_fetch_add_explicit(&storage_temp_sequence,1U,memory_order_relaxed);
        int n=snprintf(temp,sizeof(temp),".vr-new-%ld-%llu",(long)getpid(),(unsigned long long)seq);
        if (n<0 || (size_t)n>=sizeof(temp)) goto io;
        fd=openat(file->directory,temp,O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC|O_NOFOLLOW,S_IRUSR|S_IWUSR);
        if (fd>=0) {temp_created=true;break;}
        if (errno!=EEXIST) goto io;
    }
    if (fd<0) goto io;
    while(written<contents_length) {
        ssize_t amount=write(fd,contents+written,contents_length-written);
        if (amount<0 && errno==EINTR) continue;
        if (amount<=0) goto io;
        written+=(size_t)amount;
    }
    struct stat identity,temp_identity;
    if (fsync(fd)!=0 || fstat(fd,&identity)!=0 || !S_ISREG(identity.st_mode) ||
        fstatat(file->directory,temp,&temp_identity,AT_SYMLINK_NOFOLLOW)!=0 ||
        identity.st_dev!=temp_identity.st_dev || identity.st_ino!=temp_identity.st_ino) goto io;
    file->device=identity.st_dev;file->inode=identity.st_ino;
    /* linkat is atomic no-replace; a preexisting regular or symlink name is
     * never overwritten. Only the temporary file we created is linked. */
    if (linkat(file->directory,temp,file->directory,file->name,0)!=0) {
        if (errno==EEXIST) {
            vr_error_set(error,VR_ERROR_CONFLICT,"new storage file already exists");goto done;
        }
        goto io;
    }
    published=true;
    if (!same_installed_file(file) || unlinkat(file->directory,temp,0)!=0) goto io;
    temp_created=false;
    if (close(fd)!=0) {fd=-1;goto io;} fd=-1;
    if (fsync(file->directory)!=0) goto io;
    okay=true;*installed=file;vr_error_clear(error);goto done;
io:
    vr_error_set(error,VR_ERROR_INTERNAL,"new storage file unavailable");
done:
    if (fd>=0) (void)close(fd);
    if (temp_created) (void)unlinkat(file->directory,temp,0);
    if (!okay) {
        if (published && same_installed_file(file)) {
            (void)unlinkat(file->directory,file->name,0);(void)fsync(file->directory);
        }
        if (file->directory>=0) (void)close(file->directory);
        free(file);
    }
    return okay;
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
