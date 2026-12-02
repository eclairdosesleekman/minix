/*
 * Collect regular-file size distribution after a completed MINIX install.
 * Run while the installed root and /usr (and optional /home) are mounted.
 */
#define _POSIX_C_SOURCE 200809L

#include <sys/types.h>
#include <sys/stat.h>

#include <dirent.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#ifndef PATH_MAX
#define PATH_MAX 1024
#endif

struct tree_stats {
	uint64_t files;
	uint64_t directories;
	uint64_t symlinks;
	uint64_t special_nodes;
	uint64_t file_bytes;
	uint64_t size_le_4k;
	uint64_t size_4k_64k;
	uint64_t size_64k_1m;
	uint64_t size_gt_1m;
};

static int
join_path(char *dst, size_t size, const char *parent, const char *name)
{
	int n = snprintf(dst, size, "%s/%s", parent, name);

	if (n < 0 || (size_t)n >= size) {
		errno = ENAMETOOLONG;
		return -1;
	}
	return 0;
}

static int
walk_tree(const char *path, unsigned int depth, struct tree_stats *stats)
{
	DIR *dir;
	struct dirent *entry;
	struct stat st;
	char child[PATH_MAX];

	if (depth > 1024U) {
		errno = ELOOP;
		return -1;
	}
	dir = opendir(path);
	if (dir == NULL)
		return -1;
	stats->directories++;

	errno = 0;
	while ((entry = readdir(dir)) != NULL) {
		if (strcmp(entry->d_name, ".") == 0 ||
		    strcmp(entry->d_name, "..") == 0)
			continue;
		if (join_path(child, sizeof(child), path, entry->d_name) != 0)
			goto fail;
		if (lstat(child, &st) != 0)
			goto fail;
		if (S_ISDIR(st.st_mode)) {
			if (walk_tree(child, depth + 1U, stats) != 0)
				goto fail;
		} else if (S_ISREG(st.st_mode)) {
			uint64_t bytes = st.st_size > 0 ?
			    (uint64_t)st.st_size : 0;
			stats->files++;
			stats->file_bytes += bytes;
			if (bytes <= 4U * 1024U)
				stats->size_le_4k++;
			else if (bytes <= 64U * 1024U)
				stats->size_4k_64k++;
			else if (bytes <= 1024U * 1024U)
				stats->size_64k_1m++;
			else
				stats->size_gt_1m++;
		} else if (S_ISLNK(st.st_mode)) {
			stats->symlinks++;
		} else {
			stats->special_nodes++;
		}
		errno = 0;
	}
	if (errno != 0)
		goto fail;
	if (closedir(dir) != 0)
		return -1;
	return 0;

fail:
	{
		int saved = errno;
		(void)closedir(dir);
		errno = saved;
	}
	return -1;
}

int
main(int argc, char **argv)
{
	struct tree_stats stats;
	struct stat st;
	const char *label;

	if (argc != 3 || argv[2][0] == '\0' ||
	    strchr(argv[2], ',') != NULL || strchr(argv[2], '\n') != NULL) {
		fprintf(stderr, "usage: %s mountpoint filesystem-label\n", argv[0]);
		return 2;
	}
	if (stat(argv[1], &st) != 0 || !S_ISDIR(st.st_mode)) {
		perror(argv[1]);
		return 1;
	}
	memset(&stats, 0, sizeof(stats));
	if (walk_tree(argv[1], 0, &stats) != 0) {
		perror("walk_tree");
		return 1;
	}
	label = argv[2];
	printf("%s,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64
	    ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 "\n",
	    label, stats.files, stats.directories, stats.symlinks,
	    stats.special_nodes, stats.file_bytes, stats.size_le_4k,
	    stats.size_4k_64k, stats.size_64k_1m, stats.size_gt_1m);
	return 0;
}
