#define FUSE_USE_VERSION 30
#include <fuse.h>
#include <string.h>
#include <sys/stat.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

static struct fuse_operations op;
static char *tar_buf;
static size_t tar_len;

struct tar_header {            // exactly 512 bytes
    char name[100];
    char mode[8];
    char uid[8];
    char gid[8];
    char size[12];
    char mtime[12];
    char chksum[8];
    char typeflag;
    char linkname[100];
    char magic[6];
    char version[2];
    char uname[32];
    char gname[32];
    char devmajor[8];
    char devminor[8];
    char prefix[155];
    char pad[12];
};

struct entry {
    char   path[256];      // "/dir1/1.txt"
    mode_t mode;
    uid_t  uid;
    gid_t  gid;
    off_t  size;
    time_t mtime;
    char   type;           // '0' file, '5' dir, '2' symlink
    char   linkname[101];
    char  *data;           // = tar_buf + header_offset + 512
};

#define MAX_ENTRIES 1024
static struct entry entries[MAX_ENTRIES];
static int n_entries = 0;

static struct entry *find_entry(const char *path) {
    for(int i = n_entries - 1; i >= 0; i--) // handle duplicates, last wins
        if(strcmp(entries[i].path, path) == 0)
            return &entries[i];
    return NULL;
}

static int load_tar(const char *file) {
    int fd = open(file, O_RDONLY);
    if(fd < 0) return -1;

    // get file size
    struct stat file_status;
    fstat(fd, &file_status);
    tar_len = file_status.st_size;
    tar_buf = malloc(tar_len);
    read(fd, tar_buf, tar_len);
    close(fd);
    return 0;
}

static const char *child_name(const char *parent, const char *child) {
    size_t parent_len = strlen(parent);
    if(strcmp(parent, "/") == 0) parent_len = 0;

    if(parent_len >= strlen(child)) return NULL;

    // 1. prefix match
    if(strncmp(parent, child, parent_len) != 0) return NULL;
    if(child[parent_len] != '/') return NULL; // test case 2: "/dir" must not match "/dir1"

    // 2. check for '/' after parent
    char* str = child + parent_len + 1;
    if(*str == '\0' || strchr(str, '/')) return NULL; // must be exactly one level deeper

    return str;
}

int my_readdir(const char *path, void *buffer, fuse_fill_dir_t filler, off_t offset, struct fuse_file_info *fi) {
    filler(buffer, ".", NULL, 0);
    filler(buffer, "..", NULL, 0);

    for(int i = 0; i < n_entries; i++){
        const char *name = child_name(path, entries[i].path);
        if(name) filler(buffer, name, NULL, 0);
    }
    return 0;
}

int my_getattr(const char *path, struct stat *st) {
    memset(st, 0, sizeof(*st));
    if (strcmp(path, "/") == 0) {
        // st_mode of the root directory (“/”) should be set to: S_IFDIR | 0444 (act like a read only directory)
        st->st_mode = S_IFDIR | 0444;
        return 0;
    }

    struct entry *e = find_entry(path);
    if(!e) return -ENOENT;
    // Necessary Fields of st: st_uid, st_gid, st_mtime, st_size and st_mode
    // st_mode include type and permission
    st->st_mode = e->mode & 0777; // the permisison part
    st->st_mode |= (e->type == '5' ? S_IFDIR : e->type == '2' ? S_IFLNK : S_IFREG); // the type part

    st->st_size = e->size;
    st->st_uid = e->uid;
    st->st_gid = e->gid;
    st->st_mtime = e->mtime;
    return 0;
}
int my_read(const char *path, char *buffer, size_t size, off_t offset, struct fuse_file_info *fi) {
    struct entry *e = find_entry(path);
    if(!e) return -ENOENT;

    size_t filesize = e->size;
    if(offset >= filesize) return 0;
    if(offset + size > filesize) size = filesize - offset;
    memcpy(buffer, e->data + offset, size);
    return size;
}
int my_readlink(const char *path, char *buffer, size_t size) {
    struct entry *e = find_entry(path);
    if(!e) return -ENOENT;
    if(e->type != '2') return -EINVAL;
    strncpy(buffer, e->linkname, size-1);
    buffer[size-1] = '\0';

    return 0;
}

int main(int argc, char *argv[])
{
    if(load_tar("test.tar") < 0) {
        perror("test.tar");
        return 1;
    }

    // read tar header
    int offset = 0;
    while(offset + 512 <= tar_len) {
        if(n_entries >= MAX_ENTRIES) break;
        struct tar_header *header = (struct tar_header *)(tar_buf + offset);
        if (header->name[0] == '\0') break;

        // fprintf(stderr, "Current file: %s\n", header->name);
        long size = strtol(header->size, NULL, 8); 
        
        struct entry *e = &entries[n_entries];
        snprintf(e->path, sizeof(e->path), "/%.100s", header->name);   // add the leading '/', name may not be NUL-terminated

        size_t pathlen = strlen(e->path);
        if(pathlen > 1 && e->path[pathlen-1] == '/') e->path[pathlen-1] = '\0'; // strip trailing slash
        e->mode = strtol(header->mode, NULL, 8);
        e->uid = strtol(header->uid, NULL, 8);
        e->gid = strtol(header->gid, NULL, 8);
        e->mtime = strtol(header->mtime, NULL, 8);
        e->type = header->typeflag;
        e->size = size;
        if(e->type == '2'){
            strncpy(e->linkname, header->linkname, 100);
            e->linkname[100] = '\0';
        }
        e->data = tar_buf + offset + 512;
        n_entries++;

        offset += 512 + ((size + 511) / 512) * 512;     // header + data padded to 512
    }

    // for(int i = 0; i < n_entries; i++)
    //     fprintf(stderr, "Entry: %s\n", entries[i].path);

    memset(&op, 0, sizeof(op)); 
    op.getattr = my_getattr;
    op.readdir = my_readdir;
    op.read = my_read;
    op.readlink = my_readlink;
    return fuse_main(argc, argv, &op, NULL);
}
