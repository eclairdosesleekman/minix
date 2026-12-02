/*
 * Stand-alone read-only reader for the MINIX MFS4 filesystem.
 *
 * MFS4 on-disk objects are decoded by fixed byte offsets and explicit
 * little-endian accessors.  Native C structure layout is never used.
 */
#include <sys/param.h>
#include <sys/time.h>
#ifdef _STANDALONE
#include <lib/libkern/libkern.h>
#else
#include <stddef.h>
#include <string.h>
#endif
#include <sys/stdint.h>
#include "stand.h"
#include "minixfs4.h"

#if defined(LIBSA_FS_SINGLECOMPONENT) && !defined(LIBSA_NO_FS_SYMLINK)
#define LIBSA_NO_FS_SYMLINK
#endif
#if defined(LIBSA_NO_TWIDDLE)
#define twiddle()
#endif

#define B_SIZE      4096U
#define SB_SIZE     512U
#define SB_OFFSET   1024U
#define INODE_SIZE  128U
#define INODES_PER_BLOCK 32U
#define DIRENT_SIZE 64U
#define NAME_MAX_MFS4 60U
#define NINDIR      1024U
#define N_DIRECT    7U
#define MAX_SIZE    (1ULL << 40)
#define MAX_BLOCKS  (1ULL << 32)
#define IMAP_START  68U
#define J_START     2U
#define J_BLOCKS    66U
#define J_IMAGES    64U

#define SB_MAGIC       0U
#define SB_MAJOR       8U
#define SB_MINOR       10U
#define SB_HDR_SIZE    12U
#define SB_BLOCK_SIZE  16U
#define SB_INODE_SIZE  20U
#define SB_DIRENT_SIZE 22U
#define SB_INCOMPAT    32U
#define SB_VOL_FLAGS   36U
#define SB_TOTAL_BLOCKS 40U
#define SB_TOTAL_INODES 48U
#define SB_IMAP_START  56U
#define SB_IMAP_BLOCKS 64U
#define SB_ZMAP_BLOCKS 68U
#define SB_ZMAP_START  72U
#define SB_ITABLE_START 80U
#define SB_ITABLE_BLOCKS 88U
#define SB_STATE_BLOCK 96U
#define SB_DATA_START  104U
#define SB_JOURNAL_START 112U
#define SB_JOURNAL_BLOCKS 120U
#define SB_MAX_TX_IMAGES 124U
#define SB_BACKUP_BLOCK 128U
#define SB_ROOT_INODE  136U
#define SB_MAX_FILE_SIZE 144U
#define SB_GENERATION  152U
#define SB_CRC32C      508U

#define I_MODE         0U
#define I_UID          8U
#define I_GID          12U
#define I_SIZE         16U
#define I_ATIME_NSEC   48U
#define I_MTIME_NSEC   52U
#define I_CTIME_NSEC   56U
#define I_DIRECT       64U
#define I_SINGLE       92U
#define I_DOUBLE       96U
#define I_TRIPLE       100U
#define I_RESERVED     124U

#define MFS_I_TYPE     0170000
#define MFS_I_SYMLINK  0120000
#define MFS_I_DIR      0040000

struct mfs4_super {
	uint64_t total_blocks;
	uint32_t total_inodes;
	uint64_t inode_table_start;
	uint64_t data_start;
	uint64_t backup_block;
	uint64_t max_file_size;
};

struct mfs4_inode {
	uint16_t mode;
	uint32_t uid, gid;
	uint64_t size;
	uint32_t zone[10];
};

struct mfs4_file {
	off_t seek;
	struct mfs4_super sb;
	struct mfs4_inode inode;
	u_int sectors_per_block;
	uint64_t buf_block;
	uint8_t *buf;
};

static uint16_t
getle16(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t
getle32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	    ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t
getle64(const uint8_t *p)
{
	return (uint64_t)getle32(p) | ((uint64_t)getle32(p + 4) << 32);
}

static uint32_t
crc32c(const uint8_t *p, size_t n)
{
	uint32_t crc = 0xffffffffU;
	size_t i;
	unsigned int bit;

	for (i = 0; i < n; i++) {
		crc ^= p[i];
		for (bit = 0; bit < 8; bit++)
			crc = (crc >> 1) ^
			    ((crc & 1U) ? 0x82f63b78U : 0U);
	}
	return crc ^ 0xffffffffU;
}

static uint64_t
div_round_up(uint64_t n, uint64_t d)
{
	return n / d + ((n % d) != 0);
}

/* Match the geometry checks performed by the MFS4 kernel server. */
static int
decode_super(const uint8_t *raw, uint64_t partition_blocks,
    struct mfs4_super *sb)
{
	uint64_t total, inodes, imap_start, imap_blocks;
	uint64_t zmap_start, zmap_blocks, itable_start, itable_blocks;
	uint64_t state_block, data_start, backup, max_size;
	uint32_t i;

	if (memcmp(raw + SB_MAGIC, "MFS4FS\0\0", 8) != 0)
		return EINVAL;
	if (getle16(raw + SB_MAJOR) != 4 ||
	    getle16(raw + SB_MINOR) > 0 ||
	    getle32(raw + SB_HDR_SIZE) != SB_SIZE ||
	    getle32(raw + SB_BLOCK_SIZE) != B_SIZE ||
	    getle16(raw + SB_INODE_SIZE) != INODE_SIZE ||
	    getle16(raw + SB_DIRENT_SIZE) != DIRENT_SIZE)
		return EINVAL;
	if (getle32(raw + SB_CRC32C) != crc32c(raw, SB_CRC32C))
		return EIO;
	if (getle32(raw + 52) != 0 || getle32(raw + 140) != 0 ||
	    getle32(raw + SB_VOL_FLAGS) != 0)
		return EINVAL;
	for (i = 184; i < SB_CRC32C; i++)
		if (raw[i] != 0)
			return EINVAL;

	total = getle64(raw + SB_TOTAL_BLOCKS);
	inodes = getle32(raw + SB_TOTAL_INODES);
	imap_start = getle64(raw + SB_IMAP_START);
	imap_blocks = getle32(raw + SB_IMAP_BLOCKS);
	zmap_start = getle64(raw + SB_ZMAP_START);
	zmap_blocks = getle32(raw + SB_ZMAP_BLOCKS);
	itable_start = getle64(raw + SB_ITABLE_START);
	itable_blocks = getle64(raw + SB_ITABLE_BLOCKS);
	state_block = getle64(raw + SB_STATE_BLOCK);
	data_start = getle64(raw + SB_DATA_START);
	backup = getle64(raw + SB_BACKUP_BLOCK);
	max_size = getle64(raw + SB_MAX_FILE_SIZE);

	if (total != partition_blocks || total < IMAP_START + 5 ||
	    total > MAX_BLOCKS || inodes == 0 || backup != total - 1 ||
	    imap_start != IMAP_START || max_size != MAX_SIZE ||
	    getle64(raw + SB_GENERATION) == 0)
		return EINVAL;
	if (getle64(raw + SB_JOURNAL_START) != J_START ||
	    getle32(raw + SB_JOURNAL_BLOCKS) != J_BLOCKS ||
	    getle32(raw + SB_MAX_TX_IMAGES) != J_IMAGES ||
	    getle32(raw + SB_ROOT_INODE) != 1)
		return EINVAL;

	if (imap_blocks != div_round_up(inodes + 1, B_SIZE * 8ULL) ||
	    zmap_start != imap_start + imap_blocks ||
	    itable_start != zmap_start + zmap_blocks ||
	    itable_blocks != div_round_up(inodes + 1, INODES_PER_BLOCK) ||
	    state_block != itable_start + itable_blocks ||
	    data_start != state_block + 1 || data_start >= backup)
		return EINVAL;
	if (zmap_blocks != div_round_up(backup - data_start, B_SIZE * 8ULL))
		return EINVAL;

	/* Unknown incompatibility bits mean that the inode layout may differ. */
	if (getle32(raw + SB_INCOMPAT) != 0)
		return EOPNOTSUPP;

	sb->total_blocks = total;
	sb->total_inodes = (uint32_t)inodes;
	sb->inode_table_start = itable_start;
	sb->data_start = data_start;
	sb->backup_block = backup;
	sb->max_file_size = max_size;
	return 0;
}

/*
 * efiblock_strategy uses EFI logical block addresses.  Convert 4 KiB
 * filesystem blocks using the actual media sector size (including 4Kn).
 */
static int
read_disk_block(struct open_file *f, uint64_t block, void *buffer)
{
	struct mfs4_file *fp = (struct mfs4_file *)f->f_fsdata;
	uint64_t lba;
	size_t rsize = 0;
	int rc;

	if (block >= fp->sb.total_blocks || fp->sectors_per_block == 0 ||
	    block > (uint64_t)INT64_MAX / fp->sectors_per_block)
		return EIO;
	lba = block * fp->sectors_per_block;
	twiddle();
	rc = DEV_STRATEGY(f->f_dev)(f->f_devdata, F_READ, (daddr_t)lba,
	    B_SIZE, buffer, &rsize);
	if (rc != 0)
		return rc;
	return rsize == B_SIZE ? 0 : EIO;
}

/*
 * SAIOPARTSIZE bounds the backup-superblock read to the current partition.
 * Both copies are checked; a single valid copy is sufficient, matching the
 * filesystem server's recovery policy.
 */
static int
read_super(struct open_file *f)
{
	struct mfs4_file *fp = (struct mfs4_file *)f->f_fsdata;
	uint8_t primary[SB_SIZE], backup[SB_SIZE];
	struct mfs4_super psb, bsb;
	uint64_t part_size, part_blocks;
	u_int secsize;
	int r, pmagic, bmagic, pr, br, pok, bok;

	r = DEV_IOCTL(f->f_dev)(f, SAIOPARTSIZE, &part_size);
	if (r != 0 || part_size == 0 || part_size % B_SIZE != 0)
		return EINVAL;
	part_blocks = part_size / B_SIZE;
	if (part_blocks < 2 || part_blocks > MAX_BLOCKS)
		return EINVAL;

	secsize = GETSECSIZE(f);
	if (secsize == 0 || secsize > B_SIZE || B_SIZE % secsize != 0)
		return EINVAL;
	fp->sectors_per_block = B_SIZE / secsize;
	fp->sb.total_blocks = part_blocks;

	if ((r = read_disk_block(f, 0, fp->buf)) != 0)
		return r;
	memcpy(primary, fp->buf + SB_OFFSET, SB_SIZE);
	if ((r = read_disk_block(f, part_blocks - 1, fp->buf)) != 0)
		return r;
	memcpy(backup, fp->buf, SB_SIZE);

	pmagic = memcmp(primary, "MFS4FS\0\0", 8) == 0;
	bmagic = memcmp(backup, "MFS4FS\0\0", 8) == 0;
	if (!pmagic && !bmagic)
		return EINVAL;
	pr = pmagic ? decode_super(primary, part_blocks, &psb) : EINVAL;
	br = bmagic ? decode_super(backup, part_blocks, &bsb) : EINVAL;
	pok = pmagic && pr == 0;
	bok = bmagic && br == 0;
	if (!pok && !bok) {
		if (pr == EOPNOTSUPP || br == EOPNOTSUPP)
			return EOPNOTSUPP;
		return EIO;
	}
	if (pok && bok && memcmp(primary, backup, SB_SIZE) != 0)
		return EINVAL;
	fp->sb = pok ? psb : bsb;
	return 0;
}

static int
pointer_valid(struct mfs4_file *fp, uint32_t block)
{
	return block == 0 || ((uint64_t)block >= fp->sb.data_start &&
	    (uint64_t)block < fp->sb.backup_block);
}

static int
read_inode(uint32_t ino, struct open_file *f)
{
	struct mfs4_file *fp = (struct mfs4_file *)f->f_fsdata;
	const uint8_t *raw;
	uint64_t block;
	uint32_t i;
	int r;

	if (ino == 0 || ino > fp->sb.total_inodes)
		return EIO;
	/*
	 * In MFS4 the inode number is the on-disk slot number; slot zero
	 * is reserved.  Keep this identical to mfs4_inode_location() in
	 * the kernel filesystem server.
	 */
	block = fp->sb.inode_table_start + (uint64_t)ino /
	    INODES_PER_BLOCK;
	r = read_disk_block(f, block, fp->buf);
	if (r != 0)
		return r;
	raw = fp->buf + ((ino % INODES_PER_BLOCK) * INODE_SIZE);
	memset(&fp->inode, 0, sizeof(fp->inode));
	fp->inode.mode = getle16(raw + I_MODE);
	fp->inode.uid = getle32(raw + I_UID);
	fp->inode.gid = getle32(raw + I_GID);
	fp->inode.size = getle64(raw + I_SIZE);
	if (fp->inode.mode == 0 || fp->inode.size > fp->sb.max_file_size ||
	    getle32(raw + I_RESERVED) != 0)
		return EIO;
	if (getle32(raw + I_ATIME_NSEC) >= 1000000000U ||
	    getle32(raw + I_MTIME_NSEC) >= 1000000000U ||
	    getle32(raw + I_CTIME_NSEC) >= 1000000000U)
		return EIO;
	for (i = 0; i < N_DIRECT; i++)
		fp->inode.zone[i] = getle32(raw + I_DIRECT + i * 4U);
	fp->inode.zone[7] = getle32(raw + I_SINGLE);
	fp->inode.zone[8] = getle32(raw + I_DOUBLE);
	fp->inode.zone[9] = getle32(raw + I_TRIPLE);
	for (i = 0; i < 10; i++)
		if (!pointer_valid(fp, fp->inode.zone[i]))
			return EIO;
	fp->buf_block = UINT64_MAX;
	return 0;
}

/* Return zero for a sparse hole; otherwise return the mapped disk block. */
static int
block_map(struct open_file *f, uint64_t logical, uint32_t *result)
{
	struct mfs4_file *fp = (struct mfs4_file *)f->f_fsdata;
	uint32_t index[3], depth, slot, ptr, level;
	uint64_t relative;
	int r;

	*result = 0;
	if (logical < N_DIRECT) {
		*result = fp->inode.zone[logical];
		return 0;
	}
	relative = logical - N_DIRECT;
	if (relative < NINDIR) {
		slot = 7; depth = 1; index[0] = (uint32_t)relative;
	} else if (relative < (uint64_t)NINDIR + (uint64_t)NINDIR * NINDIR) {
		relative -= NINDIR;
		slot = 8; depth = 2;
		index[0] = (uint32_t)(relative / NINDIR);
		index[1] = (uint32_t)(relative % NINDIR);
	} else {
		relative -= (uint64_t)NINDIR + (uint64_t)NINDIR * NINDIR;
		if (relative >= (uint64_t)NINDIR * NINDIR * NINDIR)
			return EFBIG;
		slot = 9; depth = 3;
		index[0] = (uint32_t)(relative / ((uint64_t)NINDIR * NINDIR));
		index[1] = (uint32_t)((relative / NINDIR) % NINDIR);
		index[2] = (uint32_t)(relative % NINDIR);
	}
	ptr = fp->inode.zone[slot];
	if (ptr == 0)
		return 0;
	for (level = 0; level < depth; level++) {
		if (!pointer_valid(fp, ptr))
			return EIO;
		if ((r = read_disk_block(f, ptr, fp->buf)) != 0)
			return r;
		ptr = getle32(fp->buf + index[level] * 4U);
		if (ptr == 0)
			return 0;
		if (!pointer_valid(fp, ptr))
			return EIO;
	}
	*result = ptr;
	return 0;
}

/* Return bytes at seek and their length, with sparse holes zero-filled. */
static int
buf_read_file(struct open_file *f, void **bufp, size_t *sizep)
{
	struct mfs4_file *fp = (struct mfs4_file *)f->f_fsdata;
	uint64_t pos, logical, remaining;
	uint32_t disk_block;
	size_t offset, size;
	int r;

	if (fp->seek < 0)
		return EINVAL;
	if ((uint64_t)fp->seek >= fp->inode.size) {
		*bufp = fp->buf; *sizep = 0; return 0;
	}
	pos = (uint64_t)fp->seek;
	logical = pos / B_SIZE;
	offset = (size_t)(pos % B_SIZE);
	if (logical != fp->buf_block) {
		if ((r = block_map(f, logical, &disk_block)) != 0)
			return r;
		if (disk_block == 0)
			memset(fp->buf, 0, B_SIZE);
		else if ((r = read_disk_block(f, disk_block, fp->buf)) != 0)
			return r;
		fp->buf_block = logical;
	}
	size = B_SIZE - offset;
	remaining = fp->inode.size - pos;
	if ((uint64_t)size > remaining)
		size = (size_t)remaining;
	*bufp = fp->buf + offset;
	*sizep = size;
	return 0;
}

static int
search_directory(const char *name, int length, struct open_file *f,
    uint32_t *ino_out)
{
	struct mfs4_file *fp = (struct mfs4_file *)f->f_fsdata;
	uint64_t pos;
	uint8_t *block;
	size_t bytes, off, nlen;
	uint32_t ino;
	int r;

	if (length <= 0 || length > NAME_MAX_MFS4)
		return ENOENT;
	if ((fp->inode.mode & MFS_I_TYPE) != MFS_I_DIR)
		return ENOTDIR;
	if (fp->inode.size % DIRENT_SIZE != 0)
		return EIO;
	for (pos = 0; pos < fp->inode.size;) {
		fp->seek = (off_t)pos;
		if ((r = buf_read_file(f, (void **)&block, &bytes)) != 0)
			return r;
		if (bytes == 0 || bytes % DIRENT_SIZE != 0)
			return EIO;
		for (off = 0; off < bytes; off += DIRENT_SIZE) {
			const uint8_t *entry = block + off;
			const char *entryname = (const char *)(entry + 4);
			if ((ino = getle32(entry)) == 0)
				continue;
			if (ino > fp->sb.total_inodes)
				return EIO;
			for (nlen = 0; nlen < NAME_MAX_MFS4 &&
			    entryname[nlen] != '\0'; nlen++)
				;
			if ((int)nlen == length &&
			    memcmp(name, entryname, nlen) == 0) {
				*ino_out = ino;
				return 0;
			}
		}
		pos += bytes;
	}
	return ENOENT;
}

__compactcall int
minixfs4_open(const char *path, struct open_file *f)
{
#ifndef LIBSA_FS_SINGLECOMPONENT
	const char *cp, *ncp;
	int c;
#endif
	struct mfs4_file *fp;
	uint32_t ino;
	int rc;
#ifndef LIBSA_NO_FS_SYMLINK
	uint32_t parent;
	int nlinks = 0, link_len, suffix_len;
	char linkbuf[MAXPATHLEN + 1];
	void *data;
	size_t data_size;
#endif

	fp = alloc(sizeof(*fp));
	if (fp == NULL)
		return ENOMEM;
	memset(fp, 0, sizeof(*fp));
	f->f_fsdata = fp;
	fp->buf_block = UINT64_MAX;
	fp->buf = alloc(B_SIZE);
	if (fp->buf == NULL) {
		rc = ENOMEM;
		goto bad;
	}
	if ((rc = read_super(f)) != 0)
		goto bad;
	ino = 1;
	if ((rc = read_inode(ino, f)) != 0)
		goto bad;

#ifndef LIBSA_FS_SINGLECOMPONENT
	cp = path;
	while (*cp != '\0') {
		while (*cp == '/') cp++;
		if (*cp == '\0') break;
		if ((fp->inode.mode & MFS_I_TYPE) != MFS_I_DIR) {
			rc = ENOTDIR; goto bad;
		}
		ncp = cp;
		while ((c = *cp) != '\0' && c != '/') cp++;
		parent = ino;
		rc = search_directory(ncp, (int)(cp - ncp), f, &ino);
		if (rc != 0) goto bad;
		if ((rc = read_inode(ino, f)) != 0) goto bad;
#ifndef LIBSA_NO_FS_SYMLINK
		if ((fp->inode.mode & MFS_I_TYPE) == MFS_I_SYMLINK) {
			suffix_len = (int)strlen(cp);
			if (fp->inode.size == 0 ||
			    fp->inode.size > MAXPATHLEN ||
			    fp->inode.size + (uint64_t)suffix_len > MAXPATHLEN ||
			    ++nlinks > MAXSYMLINKS) {
				rc = ENOENT; goto bad;
			}
			link_len = (int)fp->inode.size;
			memmove(&linkbuf[link_len], cp, (size_t)suffix_len + 1);
			fp->seek = 0;
			if ((rc = buf_read_file(f, &data, &data_size)) != 0)
				goto bad;
			if (data_size < (size_t)link_len) {
				rc = EIO; goto bad;
			}
			memcpy(linkbuf, data, (size_t)link_len);
			linkbuf[link_len] = '\0';
			cp = linkbuf;
			ino = (*cp == '/') ? 1 : parent;
			if ((rc = read_inode(ino, f)) != 0) goto bad;
		}
#endif
	}
#else
	rc = search_directory(path, (int)strlen(path), f, &ino);
	if (rc != 0) goto bad;
	if ((rc = read_inode(ino, f)) != 0) goto bad;
#endif
	fp->seek = 0;
	return 0;

bad:
	(void)minixfs4_close(f);
	return rc;
}

__compactcall int
minixfs4_close(struct open_file *f)
{
	struct mfs4_file *fp = (struct mfs4_file *)f->f_fsdata;
	f->f_fsdata = NULL;
	if (fp == NULL)
		return 0;
	if (fp->buf != NULL)
		dealloc(fp->buf, B_SIZE);
	dealloc(fp, sizeof(*fp));
	return 0;
}

__compactcall int
minixfs4_read(struct open_file *f, void *start, size_t size, size_t *resid)
{
	struct mfs4_file *fp = (struct mfs4_file *)f->f_fsdata;
	char *dst = start;
	void *src;
	size_t count, available;
	int rc = 0;

	if (fp->seek < 0)
		return EINVAL;
	while (size != 0 && (uint64_t)fp->seek < fp->inode.size) {
		if ((rc = buf_read_file(f, &src, &available)) != 0)
			break;
		if (available == 0)
			break;
		count = size < available ? size : available;
		memcpy(dst, src, count);
		dst += count;
		size -= count;
		fp->seek += (off_t)count;
	}
	if (resid != NULL)
		*resid = size;
	return rc;
}

__compactcall int
minixfs4_write(struct open_file *f, void *start, size_t size, size_t *resid)
{
	(void)f; (void)start;
	if (resid != NULL) *resid = size;
	return EROFS;
}

__compactcall off_t
minixfs4_seek(struct open_file *f, off_t offset, int where)
{
	struct mfs4_file *fp = (struct mfs4_file *)f->f_fsdata;
	off_t pos;

	switch (where) {
	case SEEK_SET:
		pos = offset;
		break;
	case SEEK_CUR:
		if ((offset > 0 && fp->seek > INT64_MAX - offset) ||
		    (offset < 0 && fp->seek < INT64_MIN - offset))
			return -1;
		pos = fp->seek + offset;
		break;
	case SEEK_END:
		if (offset > 0 && (uint64_t)offset > fp->inode.size)
			return -1;
		pos = (off_t)fp->inode.size - offset;
		break;
	default:
		return -1;
	}
	if (pos < 0)
		return -1;
	fp->seek = pos;
	return pos;
}

__compactcall int
minixfs4_stat(struct open_file *f, struct stat *sb)
{
	struct mfs4_file *fp = (struct mfs4_file *)f->f_fsdata;
	memset(sb, 0, sizeof(*sb));
	sb->st_mode = fp->inode.mode;
	sb->st_uid = fp->inode.uid;
	sb->st_gid = fp->inode.gid;
	sb->st_size = (off_t)fp->inode.size;
	return 0;
}

#if defined(LIBSA_ENABLE_LS_OP)
#include "ls.h"
static lsentry_t *
minixfs4_list(struct open_file *f, const char *pattern)
{
	struct mfs4_file *fp = (struct mfs4_file *)f->f_fsdata;
	lsentry_t *names = NULL;
	uint64_t pos;
	uint8_t *block;
	size_t bytes, off, nlen;
	int r;

	if ((fp->inode.mode & MFS_I_TYPE) != MFS_I_DIR ||
	    fp->inode.size % DIRENT_SIZE != 0)
		return NULL;
	for (pos = 0; pos < fp->inode.size;) {
		fp->seek = (off_t)pos;
		r = buf_read_file(f, (void **)&block, &bytes);
		if (r != 0 || bytes == 0 || bytes % DIRENT_SIZE != 0)
			break;
		for (off = 0; off < bytes; off += DIRENT_SIZE) {
			const uint8_t *entry = block + off;
			const char *name = (const char *)(entry + 4);
			uint32_t ino = getle32(entry);
			if (ino == 0)
				continue;
			for (nlen = 0; nlen < NAME_MAX_MFS4 &&
			    name[nlen] != '\0'; nlen++)
				;
			lsadd(&names, pattern, name, (int)nlen, ino, "?");
		}
		pos += bytes;
	}
	return names;
}

__compactcall void
minixfs4_ls(struct open_file *f, const char *pattern)
{
	lsentry_t *names = minixfs4_list(f, pattern);
	lsprint(names);
	lsfree(names);
}

#if defined(__minix) && defined(LIBSA_ENABLE_LOAD_MODS_OP)
__compactcall void
minixfs4_load_mods(struct open_file *f, const char *pattern,
    void (*funcp)(char *), char *path)
{
	lsentry_t *names = minixfs4_list(f, pattern);
	lsapply(names, pattern, funcp, path);
	lsfree(names);
}
#endif
#endif /* LIBSA_ENABLE_LS_OP */
