/*
 * Phase 4 MFS3/MFS4 live-filesystem smoke test.
 *
 * Run this binary inside MINIX against separately mounted test volumes:
 *   ./mfs4_phase4_fs_test /mnt/mfs3 MFS3
 *   ./mfs4_phase4_fs_test /mnt/mfs4 MFS4
 *
 * The same syscall workload is used for both filesystem versions so that
 * MFS3 regression behavior can be compared with the MFS4 implementation.
 */
#define _POSIX_C_SOURCE 200809L

#include <sys/types.h>
#include <sys/stat.h>

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <utime.h>

#ifndef PATH_MAX
#define PATH_MAX 1024
#endif

#define WRITE_BYTES       (300U * 1024U)
#define SPARSE_OFFSET     (5U * 1024U * 1024U)
#define TRUNCATE_BYTES    (64U * 1024U + 3U)

static int
join_path(char *dst, size_t size, const char *dir, const char *name)
{
	int n = snprintf(dst, size, "%s/%s", dir, name);

	if (n < 0 || (size_t)n >= size) {
		errno = ENAMETOOLONG;
		return -1;
	}
	return 0;
}

static int
write_all(int fd, const uint8_t *buffer, size_t length)
{
	ssize_t n;

	while (length != 0) {
		n = write(fd, buffer, length);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0) {
			if (n == 0)
				errno = EIO;
			return -1;
		}
		buffer += (size_t)n;
		length -= (size_t)n;
	}
	return 0;
}

static int
read_exact(int fd, uint8_t *buffer, size_t length)
{
	ssize_t n;

	while (length != 0) {
		n = read(fd, buffer, length);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0) {
			if (n == 0)
				errno = EIO;
			return -1;
		}
		buffer += (size_t)n;
		length -= (size_t)n;
	}
	return 0;
}

static void
cleanup_path(const char *path)
{
	if (unlink(path) != 0 && errno != ENOENT)
		perror(path);
}

int
main(int argc, char **argv)
{
	char dir[PATH_MAX], data_path[PATH_MAX], renamed_path[PATH_MAX];
	char hard_path[PATH_MAX], moved_hard_path[PATH_MAX];
	char symlink_path[PATH_MAX], subdir_path[PATH_MAX];
	char link_target[PATH_MAX];
	uint8_t *written = NULL, *readback = NULL;
	uint8_t sparse_value = 0x7d, byte = 0;
	struct stat st, hard_st, link_st;
	struct utimbuf times;
	off_t offset;
	ssize_t link_length;
	time_t now;
	int fd = -1, result = 1, dir_created = 0, n;

	if (argc != 3 || argv[1][0] != '/' || argv[2][0] == '\0') {
		fprintf(stderr, "usage: %s absolute-mountpoint MFS3|MFS4\n",
		    argv[0]);
		return 2;
	}
	if (stat(argv[1], &st) != 0 || !S_ISDIR(st.st_mode)) {
		perror(argv[1]);
		return 1;
	}

	n = snprintf(dir, sizeof(dir), "%s/.mfs4-phase4-%ld",
	    argv[1], (long)getpid());
	if (n < 0 || (size_t)n >= sizeof(dir)) {
		fprintf(stderr, "mountpoint path is too long\n");
		return 1;
	}
	if (join_path(data_path, sizeof(data_path), dir, "data") != 0 ||
	    join_path(renamed_path, sizeof(renamed_path), dir, "renamed") != 0 ||
	    join_path(hard_path, sizeof(hard_path), dir, "hardlink") != 0 ||
	    join_path(moved_hard_path, sizeof(moved_hard_path), dir,
	    "moved-hardlink") != 0 ||
	    join_path(symlink_path, sizeof(symlink_path), dir, "symlink") != 0 ||
	    join_path(subdir_path, sizeof(subdir_path), dir, "subdir") != 0) {
		perror("join_path");
		return 1;
	}
	if (mkdir(dir, 0700) != 0) {
		perror(dir);
		return 1;
	}
	dir_created = 1;

	written = malloc(WRITE_BYTES);
	readback = malloc(WRITE_BYTES);
	if (written == NULL || readback == NULL) {
		perror("malloc");
		goto out;
	}
	for (size_t i = 0; i < WRITE_BYTES; i++)
		written[i] = (uint8_t)((i * 37U + 11U) & 0xffU);

	/* Create/write/read/fsync across the 256 KiB transaction boundary. */
	fd = open(data_path, O_RDWR | O_CREAT | O_EXCL, 0600);
	if (fd < 0 || write_all(fd, written, WRITE_BYTES) != 0 ||
	    fsync(fd) != 0 || lseek(fd, 0, SEEK_SET) != 0 ||
	    read_exact(fd, readback, WRITE_BYTES) != 0 ||
	    memcmp(written, readback, WRITE_BYTES) != 0) {
		perror("create/write/read/fsync");
		goto out;
	}

	/* Descriptor truncate followed by a sparse indirect-tail write. */
	if (ftruncate(fd, (off_t)TRUNCATE_BYTES) != 0) {
		perror("ftruncate");
		goto out;
	}
	offset = (off_t)SPARSE_OFFSET;
	if (lseek(fd, offset, SEEK_SET) != offset ||
	    write_all(fd, &sparse_value, 1) != 0 || fsync(fd) != 0) {
		perror("sparse-write/fsync");
		goto out;
	}
	if (lseek(fd, offset - 1, SEEK_SET) != offset - 1 ||
	    read_exact(fd, &byte, 1) != 0 || byte != 0) {
		errno = EIO;
		perror("sparse-hole-read");
		goto out;
	}
	if (read_exact(fd, &byte, 1) != 0 || byte != sparse_value ||
	    fstat(fd, &st) != 0 || st.st_size != offset + 1) {
		errno = EIO;
		perror("sparse-tail/stat");
		goto out;
	}

	/* Path truncate and timestamp/stat semantics. */
	if (truncate(data_path, (off_t)TRUNCATE_BYTES) != 0) {
		perror("truncate");
		goto out;
	}
	now = time(NULL);
	times.actime = now - 120;
	times.modtime = now - 60;
	if (utime(data_path, &times) != 0 || stat(data_path, &st) != 0 ||
	    st.st_size != (off_t)TRUNCATE_BYTES ||
	    st.st_mtime != times.modtime) {
		errno = EIO;
		perror("utime/stat");
		goto out;
	}

	/* Rename, hard link, link count, rename-over-same-inode and unlink. */
	if (rename(data_path, renamed_path) != 0 ||
	    link(renamed_path, hard_path) != 0 ||
	    stat(renamed_path, &st) != 0 || stat(hard_path, &hard_st) != 0 ||
	    st.st_ino != hard_st.st_ino || hard_st.st_nlink < 2 ||
	    rename(hard_path, moved_hard_path) != 0 ||
	    unlink(moved_hard_path) != 0) {
		errno = EIO;
		perror("rename/link/unlink");
		goto out;
	}

	/* Symlink, lstat/stat and readlink. */
	if (symlink("renamed", symlink_path) != 0 ||
	    lstat(symlink_path, &link_st) != 0 ||
	    !S_ISLNK(link_st.st_mode) || stat(symlink_path, &link_st) != 0 ||
	    stat(renamed_path, &st) != 0 || link_st.st_ino != st.st_ino) {
		errno = EIO;
		perror("symlink/stat");
		goto out;
	}
	link_length = readlink(symlink_path, link_target,
	    sizeof(link_target) - 1);
	if (link_length != 7) {
		errno = EIO;
		perror("readlink");
		goto out;
	}
	link_target[link_length] = '\0';
	if (strcmp(link_target, "renamed") != 0) {
		errno = EIO;
		perror("readlink-target");
		goto out;
	}

	/* Directory creation/removal. */
	if (mkdir(subdir_path, 0700) != 0 || rmdir(subdir_path) != 0) {
		perror("mkdir/rmdir");
		goto out;
	}

	/*
	 * Keep an unlinked inode open, sync it, and verify descriptor I/O before
	 * final close. This exercises the live orphan path; crash recovery of a
	 * persisted orphan is a separate QEMU restart acceptance test.
	 */
	if (unlink(symlink_path) != 0 || unlink(renamed_path) != 0) {
		perror("unlink");
		goto out;
	}
	if (stat(renamed_path, &st) == 0 || errno != ENOENT) {
		errno = EIO;
		perror("unlinked-path-still-visible");
		goto out;
	}
	if (ftruncate(fd, (off_t)TRUNCATE_BYTES) != 0 ||
	    lseek(fd, 0, SEEK_SET) != 0 ||
	    write_all(fd, (const uint8_t *)"orphan-live", 11) != 0 ||
	    fsync(fd) != 0 || lseek(fd, 0, SEEK_SET) != 0 ||
	    read_exact(fd, readback, 11) != 0 ||
	    memcmp(readback, "orphan-live", 11) != 0) {
		perror("open-unlinked-fd");
		goto out;
	}
	if (close(fd) != 0) {
		fd = -1;
		perror("close-orphan");
		goto out;
	}
	fd = -1;

	printf("%s_PHASE4_FS_OK,%s\n", argv[2], argv[1]);
	result = 0;

out:
	if (fd >= 0)
		(void)close(fd);
	free(written);
	free(readback);
	cleanup_path(symlink_path);
	cleanup_path(hard_path);
	cleanup_path(moved_hard_path);
	cleanup_path(renamed_path);
	cleanup_path(data_path);
	if (dir_created && rmdir(subdir_path) != 0 && errno != ENOENT)
		perror(subdir_path);
	if (dir_created && rmdir(dir) != 0 && errno != ENOENT && result == 0) {
		perror(dir);
		result = 1;
	}
	return result;
}
