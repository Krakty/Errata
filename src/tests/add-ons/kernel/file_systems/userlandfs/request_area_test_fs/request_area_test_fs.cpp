/*
 * Copyright 2026, Thomas Lindell, tlindell@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	A file system for userlandfs_request_area_test to work on: files,
	directories and symbolic links that are kept in memory, as a FUSE
	client of the userlandfs server. It does nothing but keep what it is
	given and hand it back; everything is in one table, which is searched
	by path.

	Install it as add-ons/userlandfs/request_area_test_fs and mount it with
		mount -t userlandfs -p request_area_test_fs <directory>
*/


#define FUSE_USE_VERSION 26

#include <fuse.h>

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>


struct Node {
	char*	path;		// NULL: unused
	mode_t	mode;
	char*	data;
	size_t	size;
	time_t	modified;
};

static const int kMaxNodes = 1024;

static Node sNodes[kMaxNodes];
static pthread_mutex_t sLock = PTHREAD_MUTEX_INITIALIZER;


struct Locker {
	Locker()	{ pthread_mutex_lock(&sLock); }
	~Locker()	{ pthread_mutex_unlock(&sLock); }
};


static Node*
find_node(const char* path)
{
	for (int i = 0; i < kMaxNodes; i++) {
		if (sNodes[i].path != NULL && strcmp(sNodes[i].path, path) == 0)
			return &sNodes[i];
	}
	return NULL;
}


/*!	Whether \a path is an entry of the directory \a directory. */
static bool
is_entry_of(const char* path, const char* directory)
{
	size_t length = strlen(directory);
	if (length == 1)
		length = 0;
			// the root
	return strncmp(path, directory, length) == 0 && path[length] == '/'
		&& path[length + 1] != '\0' && strchr(path + length + 1, '/') == NULL;
}


static int
add_node(const char* path, mode_t mode, const char* data, size_t size)
{
	if (find_node(path) != NULL)
		return EEXIST;

	// the parent must be a directory
	char* parent = strdup(path);
	if (parent == NULL)
		return ENOMEM;
	char* slash = strrchr(parent, '/');
	if (slash == parent)
		slash++;
	*slash = '\0';
	Node* parentNode = find_node(parent);
	free(parent);
	if (parentNode == NULL)
		return ENOENT;
	if (!S_ISDIR(parentNode->mode))
		return ENOTDIR;

	for (int i = 0; i < kMaxNodes; i++) {
		Node& node = sNodes[i];
		if (node.path != NULL)
			continue;

		node.data = NULL;
		if (size > 0) {
			node.data = (char*)malloc(size);
			if (node.data == NULL)
				return ENOMEM;
			memcpy(node.data, data, size);
		}
		node.path = strdup(path);
		if (node.path == NULL) {
			free(node.data);
			return ENOMEM;
		}
		node.mode = mode;
		node.size = size;
		node.modified = time(NULL);
		return 0;
	}

	return ENOSPC;
}


static int
remove_node(const char* path, bool directory)
{
	Node* node = find_node(path);
	if (node == NULL)
		return ENOENT;
	if (directory != S_ISDIR(node->mode))
		return directory ? ENOTDIR : EISDIR;

	if (directory) {
		for (int i = 0; i < kMaxNodes; i++) {
			if (sNodes[i].path != NULL && is_entry_of(sNodes[i].path, path))
				return ENOTEMPTY;
		}
	}

	free(node->path);
	free(node->data);
	node->path = NULL;
	node->data = NULL;
	node->size = 0;
	return 0;
}


static int
resize_node(Node* node, off_t size)
{
	if (size < 0 || size > 64 * 1024 * 1024)
		return EFBIG;
	if ((size_t)size == node->size)
		return 0;

	char* data = NULL;
	if (size > 0) {
		data = (char*)realloc(node->data, size);
		if (data == NULL)
			return ENOMEM;
		if ((size_t)size > node->size)
			memset(data + node->size, 0, size - node->size);
	} else
		free(node->data);

	node->data = data;
	node->size = size;
	node->modified = time(NULL);
	return 0;
}


// #pragma mark - FUSE operations


static int
test_fs_getattr(const char* path, struct stat* st)
{
	Locker _;
	Node* node = find_node(path);
	if (node == NULL)
		return ENOENT;

	memset(st, 0, sizeof(*st));
	st->st_mode = node->mode;
	st->st_nlink = 1;
	st->st_size = node->size;
	st->st_blksize = 65536;
	st->st_atime = st->st_mtime = st->st_ctime = node->modified;
	return 0;
}


static int
test_fs_readlink(const char* path, char* buffer, size_t size)
{
	Locker _;
	Node* node = find_node(path);
	if (node == NULL)
		return ENOENT;
	if (!S_ISLNK(node->mode) || size == 0)
		return EINVAL;

	size_t length = node->size;
	if (length > size - 1)
		length = size - 1;
	memcpy(buffer, node->data, length);
	buffer[length] = '\0';
	return 0;
}


static int
test_fs_mknod(const char* path, mode_t mode, dev_t)
{
	Locker _;
	return add_node(path, S_IFREG | (mode & 07777), NULL, 0);
}


static int
test_fs_create(const char* path, mode_t mode, struct fuse_file_info*)
{
	Locker _;
	return add_node(path, S_IFREG | (mode & 07777), NULL, 0);
}


static int
test_fs_mkdir(const char* path, mode_t mode)
{
	Locker _;
	return add_node(path, S_IFDIR | (mode & 07777), NULL, 0);
}


static int
test_fs_unlink(const char* path)
{
	Locker _;
	return remove_node(path, false);
}


static int
test_fs_rmdir(const char* path)
{
	Locker _;
	return remove_node(path, true);
}


static int
test_fs_symlink(const char* target, const char* path)
{
	Locker _;
	return add_node(path, S_IFLNK | 0777, target, strlen(target));
}


static int
test_fs_truncate(const char* path, off_t size)
{
	Locker _;
	Node* node = find_node(path);
	if (node == NULL)
		return ENOENT;
	if (!S_ISREG(node->mode))
		return EISDIR;
	return resize_node(node, size);
}


static int
test_fs_ftruncate(const char* path, off_t size, struct fuse_file_info*)
{
	return test_fs_truncate(path, size);
}


static int
test_fs_open(const char* path, struct fuse_file_info*)
{
	Locker _;
	return find_node(path) != NULL ? 0 : ENOENT;
}


static int
test_fs_read(const char* path, char* buffer, size_t size, off_t offset,
	struct fuse_file_info*)
{
	Locker _;
	Node* node = find_node(path);
	if (node == NULL)
		return ENOENT;
	if (offset < 0 || (size_t)offset >= node->size)
		return 0;

	if (size > node->size - offset)
		size = node->size - offset;
	memcpy(buffer, node->data + offset, size);
	return size;
}


static int
test_fs_write(const char* path, const char* buffer, size_t size, off_t offset,
	struct fuse_file_info*)
{
	Locker _;
	Node* node = find_node(path);
	if (node == NULL)
		return ENOENT;
	if (offset < 0)
		return EINVAL;

	if (offset + size > node->size) {
		int error = resize_node(node, offset + size);
		if (error != 0)
			return error;
	}

	memcpy(node->data + offset, buffer, size);
	node->modified = time(NULL);
	return size;
}


static int
test_fs_statfs(const char*, struct statvfs* info)
{
	memset(info, 0, sizeof(*info));
	info->f_bsize = 4096;
	info->f_frsize = 4096;
	info->f_blocks = 64 * 1024;
	info->f_bfree = 32 * 1024;
	info->f_bavail = 32 * 1024;
	info->f_files = kMaxNodes;
	info->f_ffree = kMaxNodes / 2;
	info->f_namemax = 255;
	return 0;
}


static int
test_fs_readdir(const char* path, void* buffer, fuse_fill_dir_t filler, off_t,
	struct fuse_file_info*)
{
	Locker _;
	Node* node = find_node(path);
	if (node == NULL)
		return ENOENT;
	if (!S_ISDIR(node->mode))
		return ENOTDIR;

	filler(buffer, ".", NULL, 0);
	filler(buffer, "..", NULL, 0);
	for (int i = 0; i < kMaxNodes; i++) {
		if (sNodes[i].path != NULL && is_entry_of(sNodes[i].path, path))
			filler(buffer, strrchr(sNodes[i].path, '/') + 1, NULL, 0);
	}
	return 0;
}


static int
test_fs_nothing(const char*, struct fuse_file_info*)
{
	return 0;
}


static int
test_fs_fsync(const char*, int, struct fuse_file_info*)
{
	return 0;
}


static int
test_fs_chmod(const char* path, mode_t mode)
{
	Locker _;
	Node* node = find_node(path);
	if (node == NULL)
		return ENOENT;
	node->mode = (node->mode & S_IFMT) | (mode & 07777);
	return 0;
}


static int
test_fs_chown(const char*, uid_t, gid_t)
{
	return 0;
}


static int
test_fs_utimens(const char*, const struct timespec[2])
{
	return 0;
}


int
main(int argc, char** argv)
{
	sNodes[0].path = strdup("/");
	sNodes[0].mode = S_IFDIR | 0777;
	sNodes[0].modified = time(NULL);

	static struct fuse_operations operations;
	memset(&operations, 0, sizeof(operations));
	operations.getattr = test_fs_getattr;
	operations.readlink = test_fs_readlink;
	operations.mknod = test_fs_mknod;
	operations.create = test_fs_create;
	operations.mkdir = test_fs_mkdir;
	operations.unlink = test_fs_unlink;
	operations.rmdir = test_fs_rmdir;
	operations.symlink = test_fs_symlink;
	operations.truncate = test_fs_truncate;
	operations.ftruncate = test_fs_ftruncate;
	operations.open = test_fs_open;
	operations.read = test_fs_read;
	operations.write = test_fs_write;
	operations.statfs = test_fs_statfs;
	operations.flush = test_fs_nothing;
	operations.release = test_fs_nothing;
	operations.fsync = test_fs_fsync;
	operations.opendir = test_fs_nothing;
	operations.readdir = test_fs_readdir;
	operations.releasedir = test_fs_nothing;
	operations.chmod = test_fs_chmod;
	operations.chown = test_fs_chown;
	operations.utimens = test_fs_utimens;

	return fuse_main(argc, argv, &operations, NULL);
}
