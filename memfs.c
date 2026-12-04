
#define FUSE_USE_VERSION 26

#include <fuse.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <errno.h>
#include <sys/time.h>
#include <libgen.h>
#include "node.h"
#include "dir.h"
#include "statistics.h"
#include "locks.h"
#include <pthread.h>

#define BLOCKSIZE 4096

#define O_WRITE(flags) ((flags) & (O_RDWR | O_WRONLY))
#define O_READ(flags)  (((flags) & (O_RDWR | O_RDONLY)) | !O_WRITE(flags))

#define U_ATIME (1 << 0)
#define U_CTIME (1 << 1)
#define U_MTIME (1 << 2)

// Locking rules:
//  - tree_lock protects the directory structure: the entry lists of directories, st_mode and
//    st_nlink of every node, and node lifetime (a node is only freed with tree_lock held for writing).
//  - node->lock protects everything else of a node: the contents of a file or symlink (data,
//    st_size, st_blocks), uid/gid, the timestamps, fd_count and delete_on_close.
//  - tree_lock is always taken before a node lock, and a thread holds at most one node lock at a time.
//  - read() and write() take only the node lock: the open file handle keeps fd_count > 0, so the
//    node cannot be freed while they use it.
struct filesystem {
  struct node *root;
  struct rwmutex tree_lock;
};

struct filehandle {
  struct node *node;
  int o_flags;
};

struct filesystem the_fs;


//
// Utility functions
//

char * safe_dirname(const char *msg) {
  char *buf = strdup(msg);
  char *dir = dirname(buf);
  char *res = strdup(dir);
  free(buf);
  return res;
}

char * safe_basename(const char *msg) {
  char *buf = strdup(msg);
  char *nam = basename(buf);
  char *res = strdup(nam);
  free(buf);
  return res;
}

int getnodebypath(const char *path, struct filesystem *fs, struct node **node) {
  return getnoderelativeto(path, fs->root, node);
}

static void update_times(struct node *node, int which) {
  time_t now = time(0);
  if(which & U_ATIME) node->vstat.st_atime = now;
  if(which & U_CTIME) node->vstat.st_ctime = now;
  if(which & U_MTIME) node->vstat.st_mtime = now;
}

static void freenode(struct node *node) {
  rwmutex_destroy(&node->lock);
  if(node->data) free(node->data);
  free(node);
}

static void copystat(struct node *node, struct stat *stbuf) {
  rwmutex_read_lock(&node->lock);  // NODE READ LOCK
  *stbuf = node->vstat;
  rwmutex_read_unlock(&node->lock);  // NODE READ UNLOCK
}

static int initstat(struct node *node, mode_t mode) {
  struct stat *stbuf = &node->vstat;
  memset(stbuf, 0, sizeof(struct stat));
  stbuf->st_mode  = mode;
  stbuf->st_nlink = 0;
  update_times(node, U_ATIME | U_MTIME | U_CTIME);
  return 1;
}

static int createentry_locked(const char *path, mode_t mode, struct node **node) {
  char *dirpath = safe_dirname(path);

  // Find parent node
  struct node *dir;
  int ret = getnodebypath(dirpath, &the_fs, &dir);
  free(dirpath);
  if(!ret) {
    return -errno;
  }

  // Create new node
  *node = malloc(sizeof(struct node));
  if(!*node) {
    return -ENOMEM;
  }

  rwmutex_init(&(*node)->lock);
  (*node)->data = NULL;
  (*node)->fd_count = 0;
  (*node)->delete_on_close = 0;

  // Initialize stats
  if(!initstat(*node, mode)) {
    freenode(*node);
    return -errno;
  }

  struct fuse_context *ctx = fuse_get_context();
  (*node)->vstat.st_uid = ctx->uid;
  (*node)->vstat.st_gid = ctx->gid;

  // Add to parent directory
  if(!dir_add_alloc(dir, safe_basename(path), *node, 0)) {
    freenode(*node);
    return -errno;
  }

  return 0;
}


//
// Filesystem entry points
//

static int memfs_getattr(const char *path, struct stat *stbuf) {
  struct node *node;
  rwmutex_read_lock(&the_fs.tree_lock);  // READ LOCK

  if(!getnodebypath(path, &the_fs, &node)) {
    rwmutex_read_unlock(&the_fs.tree_lock);  // READ UNLOCK
    return -errno;
  }

  rwmutex_read_lock(&node->lock);  // NODE READ LOCK
  stbuf->st_mode   = node->vstat.st_mode;
  stbuf->st_nlink  = node->vstat.st_nlink;
  stbuf->st_size   = node->vstat.st_size;
  stbuf->st_blocks = node->vstat.st_blocks;
  stbuf->st_uid    = node->vstat.st_uid;
  stbuf->st_gid    = node->vstat.st_gid;
  stbuf->st_mtime  = node->vstat.st_mtime;
  stbuf->st_atime  = node->vstat.st_atime;
  stbuf->st_ctime  = node->vstat.st_ctime;
  rwmutex_read_unlock(&node->lock);  // NODE READ UNLOCK

  // Directories contain the implicit hardlink '.'
  if(S_ISDIR(node->vstat.st_mode)) {
    stbuf->st_nlink++;
  }
  
  rwmutex_read_unlock(&the_fs.tree_lock);  // READ UNLOCK
  return 0;
}

static int memfs_readlink(const char *path, char *buf, size_t size) {
  struct node *node;
  rwmutex_read_lock(&the_fs.tree_lock);  // READ LOCK

  if(!getnodebypath(path, &the_fs, &node)) {
    rwmutex_read_unlock(&the_fs.tree_lock);  // READ UNLOCK
    return -errno;
  }

  
  if(!S_ISLNK(node->vstat.st_mode)) {
    rwmutex_read_unlock(&the_fs.tree_lock);  // READ UNLOCK
    return -ENOLINK;
  }
  
  // Fuse breaks compatibility with other readlink() implementations as we cannot use the return
  // value to indicate how many bytes were written. Instead, we need to null-terminate the string,
  // unless the buffer is not large enough to hold the path. In that case, fuse will null-terminate
  // the string before passing it on.
  rwmutex_read_lock(&node->lock);  // NODE READ LOCK
  if(node->vstat.st_size > size) {
    memcpy(buf, node->data, size);
  } else {
    strcpy(buf, node->data);
  }
  rwmutex_read_unlock(&node->lock);  // NODE READ UNLOCK

  rwmutex_read_unlock(&the_fs.tree_lock);  // READ UNLOCK
  return 0;
}

static int memfs_readdir(const char *path, void *buf, fuse_fill_dir_t filler, off_t offset, struct fuse_file_info *fi) {
  struct node *dir;
  rwmutex_read_lock(&the_fs.tree_lock);  // READ LOCK

  if(!getnodebypath(path, &the_fs, &dir)) {
    rwmutex_read_unlock(&the_fs.tree_lock);  // READ UNLOCK
    return -errno;
  }
  
  if(!S_ISDIR(dir->vstat.st_mode)) {
    rwmutex_read_unlock(&the_fs.tree_lock);  // READ UNLOCK
    return -ENOTDIR;
  }

  // Each node's attributes are copied under its own lock, one node at a time.
  struct stat st;

  copystat(dir, &st);
  filler(buf, ".",  &st, 0);
  if(dir == the_fs.root) {
    filler(buf, "..", NULL, 0);
  } else {
    char *parent_path = safe_dirname(path);
    struct node *parent;

    getnodebypath(parent_path, &the_fs, &parent);
    
    free(parent_path);
    copystat(parent, &st);
    filler(buf, "..", &st, 0);
  }
  
  struct direntry *entry = dir->data;
  while(entry != NULL) {
    copystat(entry->node, &st);
    if(filler(buf, entry->name, &st, 0))
    break;
  entry = entry->next;
}

  rwmutex_read_unlock(&the_fs.tree_lock);  // READ UNLOCK
  return 0;
}

static int memfs_mknod_locked(const char *path, mode_t mode, dev_t rdev) {
  struct node *node;
  
  int res = createentry_locked(path, mode, &node);
  
  if(res) return res;
  fprintf(stderr, "[mknod] path: %s\n", path);
  
  if(S_ISREG(mode)) {
    node->data = NULL;
    node->vstat.st_blocks = 0;
  } else {
    return -ENOSYS;
  }
  
  return 0;
}


static int memfs_mknod(const char *path, mode_t mode, dev_t rdev) {
  int ret;
  rwmutex_write_lock(&the_fs.tree_lock);  // WRITE LOCK
  ret = memfs_mknod_locked(path, mode, rdev);
  rwmutex_write_unlock(&the_fs.tree_lock);  // WRITE UNLOCK
  return ret;
}

static int memfs_mkdir(const char *path, mode_t mode) {
  struct node *node;
  rwmutex_write_lock(&the_fs.tree_lock);  // WRITE LOCK

  int res = createentry_locked(path, S_IFDIR | mode, &node);
  
  if(res) {
    rwmutex_write_unlock(&the_fs.tree_lock);  // WRITE UNLOCK
    return res;
  }
  
  // No entries
  node->data = NULL;
  
  rwmutex_write_unlock(&the_fs.tree_lock);  // WRITE UNLOCK
  return 0;
}

static int memfs_unlink_locked(const char *path) {
  char *dirpath, *name;
  struct node *dir, *node;

  // Find inode
  if(!getnodebypath(path, &the_fs, &node)) {
    return -errno;
  }
  
  if(S_ISDIR(node->vstat.st_mode)) {
    return -EISDIR;
  }
  
  dirpath = safe_dirname(path);
  
  // Find parent inode
  if(!getnodebypath(dirpath, &the_fs, &dir)) {
    free(dirpath);
    return -errno;
  }
  
  free(dirpath);

  name = safe_basename(path);

  // Find directory entry in parent
  if(!dir_remove(dir, name)) {
    free(name);
    return -errno;
  }

  free(name);

  // If the link count is zero, delete the associated data
  if(node->vstat.st_nlink == 0) {
    int can_free;

    rwmutex_write_lock(&node->lock);  // NODE WRITE LOCK
    can_free = (node->fd_count == 0);
    if(!can_free) {
      // There are open file descriptors, schedule deletion
      node->delete_on_close = 1;
    }
    rwmutex_write_unlock(&node->lock);  // NODE WRITE UNLOCK

    if(can_free) {
      // No open file descriptors and we hold tree_lock for writing, so no other thread can
      // reach this node or be waiting on its lock: we can safely delete it
      freenode(node);
    }
  }

  return 0;
}


static int memfs_unlink(const char *path) {
  int ret;
  rwmutex_write_lock(&the_fs.tree_lock);  // WRITE LOCK
  ret = memfs_unlink_locked(path);
  rwmutex_write_unlock(&the_fs.tree_lock);  // WRITE UNLOCK
  return ret;
}

static int memfs_rmdir(const char *path) {
  char *dirpath, *name;
  struct node *dir, *node;

  // Find inode
  rwmutex_write_lock(&the_fs.tree_lock);  // WRITE LOCK

  if(!getnodebypath(path, &the_fs, &node)) {
    rwmutex_write_unlock(&the_fs.tree_lock);  // WRITE UNLOCK
    return -errno;
  }
  
  if(!S_ISDIR(node->vstat.st_mode)) {
    rwmutex_write_unlock(&the_fs.tree_lock);  // WRITE UNLOCK
    return -ENOTDIR;
  }

  // Check if directory is empty
  if(node->data != NULL) {
    rwmutex_write_unlock(&the_fs.tree_lock);  // WRITE UNLOCK
    return -ENOTEMPTY;
  }

  dirpath = safe_dirname(path);

  // Find parent inode

  if(!getnodebypath(dirpath, &the_fs, &dir)) {
    rwmutex_write_unlock(&the_fs.tree_lock);  // WRITE UNLOCK
    free(dirpath);
    return -errno;
  }
  
  free(dirpath);
  
  name = safe_basename(path);

  // Find directory entry in parent
  if(!dir_remove(dir, name)) {
    rwmutex_write_unlock(&the_fs.tree_lock);  // WRITE UNLOCK
    free(name);
    return -errno;
  }
  
  free(name);
  
  freenode(node);
  
  rwmutex_write_unlock(&the_fs.tree_lock);  // WRITE UNLOCK
  return 0;
}

static int memfs_symlink(const char *from, const char *to) {
  struct node *node;
  rwmutex_write_lock(&the_fs.tree_lock);  // WRITE LOCK

  int res = createentry_locked(to, S_IFLNK | 0766, &node);

  if(res) {
    rwmutex_write_unlock(&the_fs.tree_lock);  // WRITE UNLOCK
    return res;
  }
  
  node->data = strdup(from);
  node->vstat.st_size = strlen(from);
  
  rwmutex_write_unlock(&the_fs.tree_lock);  // WRITE UNLOCK
  return 0;
}

// TODO: Adapt to description: https://linux.die.net/man/2/rename
static int memfs_rename(const char *from, const char *to) {
  char *fromdir, *fromnam, *todir, *tonam;
  struct node *node, *fromdirnode, *todirnode;
  rwmutex_write_lock(&the_fs.tree_lock);  // WRITE LOCK
  
  if(!getnodebypath(from, &the_fs, &node)) {
    rwmutex_write_unlock(&the_fs.tree_lock);  // WRITE UNLOCK
    return -errno;
  }
  
  fromdir = safe_dirname(from);
  
  if(!getnodebypath(fromdir, &the_fs, &fromdirnode)) {
    rwmutex_write_unlock(&the_fs.tree_lock);  // WRITE UNLOCK
    free(fromdir);
    return -errno;
  }
  
  free(fromdir);
  
  todir = safe_dirname(to);
  
  if(!getnodebypath(todir, &the_fs, &todirnode)) {
    rwmutex_write_unlock(&the_fs.tree_lock);  // WRITE UNLOCK
    free(todir);
    return -errno;
  }
  
  free(todir);
  
  tonam = safe_basename(to);
  
  // TODO: When replacing, perform the same things as when unlinking
  if(!dir_add_alloc(todirnode, tonam, node, 1)) {
    rwmutex_write_unlock(&the_fs.tree_lock);  // WRITE UNLOCK
    free(tonam);
    return -errno;
  }

  free(tonam);
  
  fromnam = safe_basename(from);
  
  if(!dir_remove(fromdirnode, fromnam)) {
    rwmutex_write_unlock(&the_fs.tree_lock);  // WRITE UNLOCK
    free(fromnam);
    return -errno;
  }
  
  free(fromnam);
  
  rwmutex_write_unlock(&the_fs.tree_lock);  // WRITE UNLOCK
  return 0;
}

static int memfs_link(const char *from, const char *to) {
  char *todir, *tonam;
  struct node *node, *todirnode;
  rwmutex_write_lock(&the_fs.tree_lock);  // WRITE LOCK
  
  if(!getnodebypath(from, &the_fs, &node)) {
    rwmutex_write_unlock(&the_fs.tree_lock);  // WRITE UNLOCK
    return -errno;
  }
  
  todir = safe_dirname(to);
  
  if(!getnodebypath(todir, &the_fs, &todirnode)) {
    rwmutex_write_unlock(&the_fs.tree_lock);  // WRITE UNLOCK
    free(todir);
    return -errno;
  }
  
  free(todir);
  
  tonam = safe_basename(to);

  if(!dir_add_alloc(todirnode, tonam, node, 0)) {
    rwmutex_write_unlock(&the_fs.tree_lock);  // WRITE UNLOCK
    free(tonam);
    return -errno;
  }
  
  free(tonam);
  
  rwmutex_write_unlock(&the_fs.tree_lock);  // WRITE UNLOCK
  return 0;
}

static int memfs_chmod(const char *path, mode_t mode) {
  struct node *node;
  rwmutex_write_lock(&the_fs.tree_lock);  // WRITE LOCK
  
  if(!getnodebypath(path, &the_fs, &node)) {
    rwmutex_write_unlock(&the_fs.tree_lock);  // WRITE UNLOCK
    return -errno;
  }
  
  mode_t mask = S_ISUID | S_ISGID | S_ISVTX |
  S_IRUSR | S_IWUSR | S_IXUSR |
  S_IRGRP | S_IWGRP | S_IXGRP |
  S_IROTH | S_IWOTH | S_IXOTH;
  
  // st_mode is read by path lookups, so it is changed under tree_lock held for writing
  rwmutex_write_lock(&node->lock);  // NODE WRITE LOCK
  node->vstat.st_mode = (node->vstat.st_mode & ~mask) | (mode & mask);
  
  update_times(node, U_CTIME);
  rwmutex_write_unlock(&node->lock);  // NODE WRITE UNLOCK
  
  rwmutex_write_unlock(&the_fs.tree_lock);  // WRITE UNLOCK
  return 0;
}

static int memfs_chown(const char *path, uid_t uid, gid_t gid) {
  struct node *node;
  rwmutex_read_lock(&the_fs.tree_lock);  // READ LOCK
  
  if(!getnodebypath(path, &the_fs, &node)) {
    rwmutex_read_unlock(&the_fs.tree_lock);  // READ UNLOCK
    return -errno;
  }
  
  rwmutex_write_lock(&node->lock);  // NODE WRITE LOCK
  node->vstat.st_uid = uid;
  node->vstat.st_gid = gid;
  
  update_times(node, U_CTIME);
  rwmutex_write_unlock(&node->lock);  // NODE WRITE UNLOCK
  
  rwmutex_read_unlock(&the_fs.tree_lock);  // READ UNLOCK
  return 0;
}

static int memfs_utimens(const char *path, const struct timespec ts[2]) {
  struct node *node;
  rwmutex_read_lock(&the_fs.tree_lock);  // READ LOCK
  
  if(!getnodebypath(path, &the_fs, &node)) {
    rwmutex_read_unlock(&the_fs.tree_lock);  // READ UNLOCK
    return -errno;
  }
  
  rwmutex_write_lock(&node->lock);  // NODE WRITE LOCK
  node->vstat.st_atime = ts[0].tv_sec;
  node->vstat.st_mtime = ts[1].tv_sec;
  rwmutex_write_unlock(&node->lock);  // NODE WRITE UNLOCK
  
  rwmutex_read_unlock(&the_fs.tree_lock);  // READ UNLOCK
  return 0;
}

static int memfs_truncate(const char *path, off_t size) {
  struct node *node;
  int ret = 0;

  // truncate() gets a path and not an open file handle, so tree_lock (as a reader) is what keeps
  // the node from being freed; it is held until the end.
  rwmutex_read_lock(&the_fs.tree_lock);  // READ LOCK
  
  if(!getnodebypath(path, &the_fs, &node)) {
    rwmutex_read_unlock(&the_fs.tree_lock);  // READ UNLOCK
    return -errno;
  }

  rwmutex_write_lock(&node->lock);  // NODE WRITE LOCK
  
  // Calculate new block count
  blkcnt_t newblkcnt = (size + BLOCKSIZE - 1) / BLOCKSIZE;
  blkcnt_t oldblkcnt = node->vstat.st_blocks;
  
  if(oldblkcnt < newblkcnt) {
    // Allocate additional memory
    void *newdata = malloc(newblkcnt * BLOCKSIZE);
    if(!newdata) {
      ret = -ENOMEM;
      goto out;
    }

    memcpy(newdata, node->data, node->vstat.st_size);
    free(node->data);
    node->data = newdata;
  } else if(oldblkcnt > newblkcnt) {
    // Allocate new memory so we can free the unnecessarily large memory
    void *newdata = malloc(newblkcnt * BLOCKSIZE);
    if(!newdata) {
      ret = -ENOMEM;
      goto out;
    }
    
    memcpy(newdata, node->data, size);
    free(node->data);
    node->data = newdata;
  }
  
  // Fill additional memory with zeroes
  if(node->vstat.st_size < size) {
    memset((char *) node->data + node->vstat.st_size, 0, size - node->vstat.st_size);
  }
  
  // Update file size
  node->vstat.st_size = size;
  node->vstat.st_blocks = newblkcnt;

out:
  rwmutex_write_unlock(&node->lock);  // NODE WRITE UNLOCK
  rwmutex_read_unlock(&the_fs.tree_lock);  // READ UNLOCK
  return ret;
}

static int memfs_open_locked(const char *path, struct fuse_file_info *fi) {
  struct node *node;
  fprintf(stderr, "[open] path: %s\n", path);
  
  if(!getnodebypath(path, &the_fs, &node)) {
    return -errno;
  }
  
  if(!S_ISREG(node->vstat.st_mode)) {
    if(S_ISDIR(node->vstat.st_mode)) {
      return -EISDIR;
    }
  }

  // The "file handle" is a pointer to a struct we use to keep track of the inode and the
  // flags passed to open().
  struct filehandle *fh = malloc(sizeof(struct filehandle));
  fh->node    = node;
  fh->o_flags = fi->flags;

  fi->fh = (uint64_t) fh;

  rwmutex_write_lock(&node->lock);  // NODE WRITE LOCK

  // Update file timestamps
  update_times(node, U_ATIME);

  node->fd_count++;

  rwmutex_write_unlock(&node->lock);  // NODE WRITE UNLOCK

  return 0;
}


static int memfs_open(const char *path, struct fuse_file_info *fi) {
  int ret;
  rwmutex_read_lock(&the_fs.tree_lock);  // READ LOCK
  ret = memfs_open_locked(path, fi);
  rwmutex_read_unlock(&the_fs.tree_lock);  // READ UNLOCK
  return ret;
}

static int memfs_create(const char *path, mode_t mode,
                        struct fuse_file_info *fi) {
    int ret;
    fprintf(stderr, "[create] path: %s\n", path);
    
    /* Create a regular file */
    rwmutex_write_lock(&the_fs.tree_lock);  // WRITE LOCK

    ret = memfs_mknod_locked(path, S_IFREG | mode, 0);
    if (ret != 0) {
      rwmutex_write_unlock(&the_fs.tree_lock);  // WRITE UNLOCK
      return ret;
    }
  
  /* Open the newly created file */
    ret = memfs_open_locked(path, fi);
    if (ret != 0) {
      /* Roll back creation if opening fails */
      memfs_unlink_locked(path);
      rwmutex_write_unlock(&the_fs.tree_lock);  // WRITE UNLOCK
      return ret;
    }
  
    rwmutex_write_unlock(&the_fs.tree_lock);  // WRITE UNLOCK
    return 0;
}

static int memfs_read(const char *path, char *buf, size_t size, off_t offset, struct fuse_file_info *fi) {
  struct filehandle *fh = (struct filehandle *) fi->fh;
  struct node *node;

  // Check whether the file was opened for reading
  if(!O_READ(fh->o_flags)) {
    return -EACCES;
  }

  node = fh->node;

  // Phase 1: copy the data while holding the node lock as a reader, so many reads of the same
  // file run in parallel. tree_lock is not needed: the open file handle keeps the node alive.
  rwmutex_read_lock(&node->lock);  // NODE READ LOCK

  off_t filesize = node->vstat.st_size;

  // Check whether offset is at or beyond the end of file
  if(offset >= filesize) {
    rwmutex_read_unlock(&node->lock);  // NODE READ UNLOCK
    return 0;
  }

  // Calculate number of bytes to copy
  size_t avail = filesize - offset;
  size_t n = (size < avail) ? size : avail;

  // Copy file contents
  memcpy(buf, node->data + offset, n);

  rwmutex_read_unlock(&node->lock);  // NODE READ UNLOCK

  // Phase 2: updating atime modifies the node, so it needs the node lock as a writer.
  rwmutex_read_lock(&the_fs.tree_lock);  // READ LOCK

  // Other threads may have run between the two phases, so look the file up again. If the path
  // no longer leads to the node we read from (it was renamed or deleted), skip the atime update.
  if(getnodebypath(path, &the_fs, &node) && node == fh->node) {
    rwmutex_write_lock(&node->lock);  // NODE WRITE LOCK
    update_times(node, U_ATIME);
    rwmutex_write_unlock(&node->lock);  // NODE WRITE UNLOCK
  }

  rwmutex_read_unlock(&the_fs.tree_lock);  // READ UNLOCK
  return n;
}

static int memfs_write(const char *path, const char *buf, size_t size, off_t offset, struct fuse_file_info *fi) {
  struct filehandle *fh = (struct filehandle *) fi->fh;

  // Check whether the file was opened for writing
  if(!O_WRITE(fh->o_flags)) {
    return -EACCES;
  }

  struct node *node = fh->node;

  // Only the node lock: the open file handle keeps the node alive, and writes to different
  // files run in parallel.
  rwmutex_write_lock(&node->lock);  // NODE WRITE LOCK

  // Calculate number of required blocks
  blkcnt_t req_blocks = (offset + size + BLOCKSIZE - 1) / BLOCKSIZE;

  if(node->vstat.st_blocks < req_blocks) {
    // Allocate more memory
    void *newdata = malloc(req_blocks * BLOCKSIZE);
    if(!newdata) {
      rwmutex_write_unlock(&node->lock);  // NODE WRITE UNLOCK
      return -ENOMEM;
    }

    // Copy old contents
    if(node->data != NULL) {
      memcpy(newdata, node->data, node->vstat.st_size);
      free(node->data);
    }

    // Update allocation information
    node->data = newdata;
    node->vstat.st_blocks = req_blocks;
  }

  // Write to file buffer
  memcpy(((char *) node->data) + offset, buf, size);

  // Update file size if necessary
  off_t minsize = offset + size;
  if(minsize > node->vstat.st_size) {
    node->vstat.st_size = minsize;
  }

  update_times(node, U_CTIME | U_MTIME);

  rwmutex_write_unlock(&node->lock);  // NODE WRITE UNLOCK
  return size;
}

static int memfs_release(const char *path, struct fuse_file_info *fi) {
  struct filehandle *fh = (struct filehandle *) fi->fh;
  struct node *node = fh->node;
  int can_free;

  // Freeing a node requires tree_lock held for writing
  rwmutex_write_lock(&the_fs.tree_lock);  // WRITE LOCK

  rwmutex_write_lock(&node->lock);  // NODE WRITE LOCK
  can_free = (--node->fd_count == 0) && node->delete_on_close;
  rwmutex_write_unlock(&node->lock);  // NODE WRITE UNLOCK

  // If the file was deleted but we could not free it due to open file descriptors,
  // free the node and its data after all file descriptors have been closed.
  if(can_free) {
    freenode(node);
  }

  // Free "file handle"
  free(fh);

  rwmutex_write_unlock(&the_fs.tree_lock);  // WRITE UNLOCK
  return 0;
}

static struct fuse_operations memfs_oper = {
  .getattr      = memfs_getattr,  // LOGIKA ETOIMO
  .readlink     = memfs_readlink,  // LOGIKA ETOIMO
  .readdir      = memfs_readdir,  // LOGIKA ETOIMO
  .mknod        = memfs_mknod,  // LOGIKA ETOIMO
  .mkdir        = memfs_mkdir,  // LOGIKA ETOIMO
  .symlink      = memfs_symlink,  // LOGIKA ETOIMO
  .unlink       = memfs_unlink,  // LOGIKA ETOIMO
  .rmdir        = memfs_rmdir,  // LOGIKA ETOIMO
  .rename       = memfs_rename,  // LOGIKA ETOIMO
  .link         = memfs_link,  // LOGIKA ETOIMO
  .chmod        = memfs_chmod,  // LOGIKA ETOIMO
  .chown        = memfs_chown,  // LOGIKA ETOIMO
  .truncate     = memfs_truncate,  // LOGIKA ETOIMO
  .utimens      = memfs_utimens,  // LOGIKA ETOIMO
  .open         = memfs_open,  // LOGIKA ETOIMO
  .create       = memfs_create,  // LOGIKA ETOIMO
  .read         = memfs_read,  // LOGIKA ETOIMO
  .write        = memfs_write,  // LOGIKA ETOIMO
  .release      = memfs_release // LOGIKA ETOIMO
};

void *collect_stats_helper(void *root) {
  while (1) {
    sleep(5);
    rwmutex_read_lock(&the_fs.tree_lock);  // READ LOCK
    collect_statistics((struct node *) root);
    rwmutex_read_unlock(&the_fs.tree_lock);  // READ UNLOCK
  }
}

//
// Application entry point
//

int main(int argc, char *argv[]) {
  // Initialize root directory
  struct node *root = malloc(sizeof(struct node));
  rwmutex_init(&the_fs.tree_lock);

  memset(root, 0, sizeof(struct node));
  rwmutex_init(&root->lock);
  initstat(root, S_IFDIR | 0755);
  root->vstat.st_uid = getuid();
  root->vstat.st_gid = getgid();

  // No entries
  root->data = NULL;

  // Set root directory of filesystem
  the_fs.root = root;

  umask(0);

  pthread_t statistics_thread;
  if (pthread_create(&statistics_thread, NULL, collect_stats_helper, the_fs.root) != 0) {
    return 1;
  }
  pthread_detach(statistics_thread);

  return fuse_main(argc, argv, &memfs_oper, NULL);
}

