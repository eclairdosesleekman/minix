/*
 * MINIX block-cache adapter for the portable MFS4 redo journal.
 *
 * VFS mutation callbacks frame each operation in one transaction. Inode,
 * allocation-map, indirect-map, directory, and state metadata are staged as
 * shadow images. File data remains in LMFS and is forced stable before the
 * journal commit point. After replay, writable mount resumes orphan-list
 * cleanup before exposing the volume to VFS.
 */
#include "fs.h"
#include <stdio.h>
#include <string.h>
#include <sys/ioc_disk.h>
#include <minix/bdev.h>
#include <minix/libminixfs.h>
#include <minix/sysutil.h>

#include "buf.h"
#include "inode.h"
#include "super.h"
#include "mfs4_journal.h"

static struct mfs4_journal_io journal_io;
static struct mfs4_journal_tx journal_tx;
static int journal_bound;
static int journal_open_readonly;
static enum mfs4_journal_runtime_state journal_state =
    MFS4_JSTATE_UNKNOWN;
static uint64_t journal_sequence = 1;
static int64_t journal_block_delta;
struct mfs4_journal_inode_ref {
	struct inode *inode;
	dev_t dev;
	ino_t number;
	uint32_t generation;
};
static struct mfs4_journal_inode_ref journal_inode_refs[NR_INODES];
static unsigned int journal_inode_count;

static int
mfs4_jio_read(void *cookie, uint64_t block, void *data)
{
	struct super_block *sp = cookie;
	struct buf *bp;
	int r;

	if (sp->s_dev == NO_DEV || block >= sp->s_mfs4_total_blocks)
		return EINVAL;
	if ((r = lmfs_get_block(&bp, sp->s_dev, block, NORMAL)) != OK)
		return r;
	memcpy(data, b_data(bp), MFS4_BLOCK_SIZE);
	put_block(bp);
	return OK;
}

static int
mfs4_jio_write(void *cookie, uint64_t block, const void *data)
{
	struct super_block *sp = cookie;
	struct buf *bp;
	int r;

	if (sp->s_dev == NO_DEV || sp->s_rd_only ||
	    block >= sp->s_mfs4_total_blocks)
		return EROFS;
	if ((r = lmfs_get_block(&bp, sp->s_dev, block, NO_READ)) != OK)
		return r;
	memcpy(b_data(bp), data, MFS4_BLOCK_SIZE);
	lmfs_markdirty(bp);
	put_block(bp);
	return OK;
}

static int
mfs4_jio_flush(void *cookie)
{
	struct super_block *sp = cookie;
	clock_t start_tick, end_tick;
	int r;

	if (sp->s_dev == NO_DEV)
		return EINVAL;

	/*
	 * File data and journal blocks are both buffered by LMFS for s_dev.
	 * Drain the entire device queue before asking the driver to flush its
	 * volatile cache; both parts of the combined B1 barrier are mandatory.
	 * Keep the two latency components separate for Phase 5 diagnostics.
	 */
	start_tick = getticks();
	r = lmfs_flushdev_err(sp->s_dev);
	end_tick = getticks();
	mfs4_journal_note_lmfs_flush_ticks((uint64_t)(end_tick - start_tick));
	if (r != OK)
		return r;

	/* Then flush the storage driver's volatile write cache. */
	start_tick = getticks();
	r = bdev_ioctl(sp->s_dev, DIOCFLUSH, NULL, NONE);
	end_tick = getticks();
	mfs4_journal_note_device_flush_ticks((uint64_t)(end_tick - start_tick));
	return r;
}

static void
mfs4_jio_fail_closed(void *cookie)
{
	struct super_block *sp = cookie;

	/* A post-commit-point failure leaves the commit record for replay. */
	sp->s_rd_only = 1;
}

static void
mfs4_journal_bind(struct super_block *sp)
{
	memset(&journal_io, 0, sizeof(journal_io));
	journal_io.cookie = sp;
	journal_io.geometry.total_blocks = sp->s_mfs4_total_blocks;
	journal_io.geometry.imap_start = sp->s_mfs4_imap_start;
	journal_io.geometry.imap_blocks = sp->s_mfs4_imap_blocks;
	journal_io.geometry.zmap_start = sp->s_mfs4_zmap_start;
	journal_io.geometry.zmap_blocks = sp->s_mfs4_zmap_blocks;
	journal_io.geometry.inode_table_start =
	    sp->s_mfs4_inode_table_start;
	journal_io.geometry.inode_table_blocks =
	    sp->s_mfs4_inode_table_blocks;
	journal_io.geometry.state_block = sp->s_mfs4_state_block;
	journal_io.geometry.data_start = sp->s_mfs4_data_start;
	journal_io.geometry.backup_block = sp->s_mfs4_backup_block;
	journal_io.geometry.volume_generation =
	    sp->s_mfs4_volume_generation;
	journal_io.read_block = mfs4_jio_read;
	journal_io.write_block = mfs4_jio_write;
	journal_io.flush = mfs4_jio_flush;
	journal_io.fail_closed = mfs4_jio_fail_closed;
	/* Each mount starts a fresh, volatile performance sample as well. */
	mfs4_journal_reset_counters();
	/* Volatile state is never trusted across mount or server restart. */
	journal_state = MFS4_JSTATE_UNKNOWN;
	journal_bound = 1;
}

static int
mfs4_journal_validate_state(struct super_block *sp, uint32_t *flags_out,
    uint32_t *orphan_out)
{
	uint8_t state[MFS4_BLOCK_SIZE];
	uint32_t i, flags;
	int r;

	if ((r = mfs4_jio_read(sp, sp->s_mfs4_state_block, state)) != OK)
		return r;
	if (memcmp(state, MFS4_STATE_MAGIC, 4) != 0 ||
	    mfs4_get_le32(state + 4) != MFS4_STATE_VERSION ||
	    mfs4_get_le64(state + MFS4_STATE_GENERATION) !=
	    sp->s_mfs4_volume_generation ||
	    mfs4_get_le32(state + MFS4_STATE_CRC32C) !=
	    mfs4_crc32c(state, MFS4_STATE_CRC32C))
		return EIO;
	for (i = 24; i < MFS4_STATE_CRC32C; i++) {
		if (state[i] != 0)
			return EIO;
	}
	flags = mfs4_get_le32(state + MFS4_STATE_FLAGS);
	if ((flags & ~MFS4_STATE_CLEAN) != 0)
		return EIO;
	if (flags_out != NULL)
		*flags_out = flags;
	if (orphan_out != NULL)
		*orphan_out = mfs4_get_le32(state + MFS4_STATE_ORPHAN_HEAD);
	return OK;
}


/* Update the filesystem clean marker through the same redo protocol. */
static int
mfs4_journal_set_clean(int clean)
{
	uint8_t *state;
	uint32_t flags;
	int r;

	if ((r = mfs4_tx_begin()) != OK)
		return r;
	if ((r = mfs4_tx_get_meta(superblock.s_mfs4_state_block,
	    MFS4_JMETA_STATE, &state)) != OK) {
		mfs4_tx_abort();
		return r;
	}
	flags = mfs4_get_le32(state + MFS4_STATE_FLAGS);
	if (clean)
		flags |= MFS4_STATE_CLEAN;
	else
		flags &= ~MFS4_STATE_CLEAN;
	mfs4_put_le32(state + MFS4_STATE_FLAGS, flags);
	mfs4_put_le32(state + MFS4_STATE_CRC32C,
	    mfs4_crc32c(state, MFS4_STATE_CRC32C));
	return mfs4_tx_commit();
}

/*
 * MFS4 mount policy:
 * - RO mount is allowed only when state is clean, orphan list empty, and the
 *   journal has no committed transaction.
 * - RW mount replays the journal, validates state, recovers orphans, initializes
 *   block-usage accounting, and durably clears CLEAN before exposing the
 *   volume to VFS.
 */
int
mfs4_journal_mount(struct super_block *sp, int readonly)
{
	int r;
	clock_t recovery_start;
	uint32_t state_flags, orphan_head;

	if (sp == NULL || sp->s_version != V4)
		return EINVAL;

	journal_open_readonly = readonly != 0;
	mfs4_journal_bind(sp);
	recovery_start = getticks();
	/* Mount is the only path that changes UNKNOWN into EMPTY/COMMITTED. */
	if ((r = mfs4_journal_mount_scan(&journal_io, &journal_state)) != OK) {
		journal_state = MFS4_JSTATE_FAILED_RO;
		superblock.s_rd_only = 1;
		mfs4_journal_note_recovery_ticks(
		    (uint64_t)(getticks() - recovery_start));
		return r;
	}

	if (readonly) {
		/* A read-only server has no committed-image shadow overlay. */
		if (journal_state != MFS4_JSTATE_EMPTY) {
			mfs4_journal_note_recovery_ticks(
			    (uint64_t)(getticks() - recovery_start));
			return EROFS;
		}
		if ((r = mfs4_journal_validate_state(sp, &state_flags,
		    &orphan_head)) != OK) {
			journal_state = MFS4_JSTATE_FAILED_RO;
			mfs4_journal_note_recovery_ticks(
			    (uint64_t)(getticks() - recovery_start));
			return r;
		}
		if (!(state_flags & MFS4_STATE_CLEAN) || orphan_head != 0) {
			mfs4_journal_note_recovery_ticks(
			    (uint64_t)(getticks() - recovery_start));
			return EROFS;
		}
		mfs4_journal_note_recovery_ticks(
		    (uint64_t)(getticks() - recovery_start));
		return OK;
	}

	/*
	 * s_mfs4_volume_flags carries the read-only-compatible feature mask.
	 * Unknown bits permit a read-only mount, but must be rejected before
	 * any RW-side flush, journal replay, or other on-disk mutation.
	 */
	if (sp->s_mfs4_volume_flags != 0) {
		mfs4_journal_note_recovery_ticks(
		    (uint64_t)(getticks() - recovery_start));
		return EOPNOTSUPP;
	}

	/* Fail closed when the device cannot promise durable journal barriers. */
	if ((r = mfs4_jio_flush(sp)) != OK) {
		journal_state = MFS4_JSTATE_FAILED_RO;
		superblock.s_rd_only = 1;
		mfs4_journal_note_recovery_ticks(
		    (uint64_t)(getticks() - recovery_start));
		return r;
	}

	/* Only a mount-time COMMITTED state may trigger journal replay. */
	if (journal_state == MFS4_JSTATE_COMMITTED &&
	    (r = mfs4_journal_mount_replay(&journal_io, &journal_state)) != OK) {
		superblock.s_rd_only = 1;
		mfs4_journal_note_recovery_ticks(
		    (uint64_t)(getticks() - recovery_start));
		return r;
	}
	if ((r = mfs4_journal_validate_state(sp, &state_flags,
	    &orphan_head)) != OK) {
		journal_state = MFS4_JSTATE_FAILED_RO;
		superblock.s_rd_only = 1;
		mfs4_journal_note_recovery_ticks(
		    (uint64_t)(getticks() - recovery_start));
		return r;
	}

	/*
	 * Orphan recovery may free blocks before fs_mount() reaches its usual
	 * accounting setup. Initialize the baseline after journal replay so
	 * mfs4_tx_commit() can safely apply each chunk's block-count delta.
	 */
	used_zones = sp->s_zones - mfs4_count_free_bits(sp, ZMAP);
	lmfs_set_blockusage(sp->s_zones, used_zones);

	/* Recovery is idempotent: the orphan head remains published until each
	 * inode's final cleanup transaction commits.
	 */
	if (orphan_head != 0) {
		if ((r = mfs4_orphan_recover()) != OK) {
			mfs4_journal_note_recovery_ticks(
			    (uint64_t)(getticks() - recovery_start));
			return r;
		}
		if ((r = mfs4_journal_validate_state(sp, &state_flags,
		    &orphan_head)) != OK) {
			mfs4_journal_note_recovery_ticks(
			    (uint64_t)(getticks() - recovery_start));
			return r;
		}
		if (orphan_head != 0) {
			mfs4_journal_note_recovery_ticks(
			    (uint64_t)(getticks() - recovery_start));
			return EIO;
		}
	}

	/* A writable mount is not complete until CLEAN=0 is durable. */
	r = mfs4_journal_set_clean(0);
	mfs4_journal_note_recovery_ticks(
	    (uint64_t)(getticks() - recovery_start));
	return r;
}

int
mfs4_tx_is_active(void)
{
	return journal_tx.active;
}

unsigned int
mfs4_tx_image_count(void)
{
	return journal_tx.active ? journal_tx.count : 0;
}

int
mfs4_tx_note_block_delta(int delta)
{
	if (!journal_tx.active)
		return EINVAL;
	if ((delta > 0 && journal_block_delta > INT64_MAX - delta) ||
	    (delta < 0 && journal_block_delta < INT64_MIN - delta))
		return EOVERFLOW;
	journal_block_delta += delta;
	return OK;
}

int
mfs4_tx_begin(void)
{
	int r;

	if (!journal_bound)
		return EINVAL;
	if (superblock.s_rd_only || journal_state == MFS4_JSTATE_FAILED_RO)
		return EROFS;
	if (journal_tx.active)
		return EBUSY;
	if (journal_state != MFS4_JSTATE_EMPTY) {
		/* UNKNOWN requires a mount scan; COMMITTED requires replay. */
		return journal_state == MFS4_JSTATE_COMMITTED ? EBUSY : EIO;
	}

	journal_block_delta = 0;
	journal_inode_count = 0;
	r = mfs4_journal_tx_begin_cached(&journal_tx, &journal_io,
	    journal_sequence++, &journal_state);
	return r;
}

int
mfs4_tx_note_inode(struct inode *rip)
{
	unsigned int i;

	if (!journal_tx.active || rip == NULL)
		return EINVAL;
	for (i = 0; i < journal_inode_count; i++) {
		if (journal_inode_refs[i].inode == rip &&
		    journal_inode_refs[i].dev == rip->i_dev &&
		    journal_inode_refs[i].number == rip->i_num &&
		    journal_inode_refs[i].generation == rip->i_generation)
			return OK;
	}
	if (journal_inode_count >= NR_INODES)
		return ENOSPC;
	journal_inode_refs[journal_inode_count].inode = rip;
	journal_inode_refs[journal_inode_count].dev = rip->i_dev;
	journal_inode_refs[journal_inode_count].number = rip->i_num;
	journal_inode_refs[journal_inode_count].generation =
	    rip->i_generation;
	journal_inode_count++;
	return OK;
}

int
mfs4_tx_get_meta(uint64_t home_block, uint32_t metadata_type,
    uint8_t **image_out)
{
	if (!journal_bound)
		return EINVAL;
	return mfs4_journal_tx_get_meta(&journal_tx, home_block,
	    metadata_type, image_out);
}

int
mfs4_tx_find_meta(uint64_t home_block, const uint8_t **image_out)
{
	if (image_out == NULL)
               return EINVAL;

       /*
        * No active transaction means that no shadow image exists.
        * Callers can then fall back to the ordinary LMFS buffer.
        */
       if (!journal_bound || !journal_tx.active)
		return ENOENT;
	return mfs4_journal_tx_find_meta(&journal_tx, home_block, image_out);
}

/*
 * Explicit transaction aborts have not written shadow metadata to home
 * blocks. Reload every inode touched by the transaction from its home inode
 * table slot so a failed callback cannot leave uncommitted fields visible in
 * the inode cache. A freshly allocated inode may decode as the all-zero free
 * inode (mode/generation both zero); that is the expected pre-transaction
 * state, not a disk error.
 */
static int
mfs4_restore_inode_refs(void)
{
	unsigned int i;
	int r, result = OK;

	for (i = 0; i < journal_inode_count; i++) {
		struct mfs4_journal_inode_ref *ref = &journal_inode_refs[i];
		struct inode *rip = ref->inode;

		if (rip == NULL || rip->i_dev != ref->dev ||
		    rip->i_num != ref->number ||
		    rip->i_generation != ref->generation)
			continue;

		r = mfs4_rw_inode(rip, READING);
		if (r != OK &&
		    !(r == EINVAL && rip->i_mode == I_NOT_ALLOC &&
		    rip->i_generation == 0)) {
			if (result == OK)
				result = r;
			continue;
		}

		/* i_update is in-core-only; pending atime may be lost on abort. */
		rip->i_update = 0;
		rip->i_zsearch = NO_ZONE;
		IN_MARKCLEAN(rip);
	}
	journal_inode_count = 0;
	return result;
}

int
mfs4_tx_commit(void)
{
	int r;

	if (!journal_tx.active)
		return EINVAL;
	r = mfs4_journal_tx_commit(&journal_tx);
	if (r != OK) {
		journal_state = MFS4_JSTATE_FAILED_RO;
		/*
		 * The journal core sets s_rd_only through fail_closed only when the
		 * commit point may have been reached. Before that point, home inode
		 * blocks are still authoritative and the cache can be restored.
		 */
		if (!superblock.s_rd_only) {
			if (mfs4_restore_inode_refs() != OK)
				superblock.s_rd_only = 1;
		} else {
			journal_inode_count = 0;
		}
		journal_block_delta = 0;
		/* A commit I/O error still fails the mounted volume closed. */
		superblock.s_rd_only = 1;
		return r;
	}
	/* The cached inode now matches the durable home image. */
	{
		unsigned int i;
		for (i = 0; i < journal_inode_count; i++) {
			struct mfs4_journal_inode_ref *ref =
			    &journal_inode_refs[i];
			if (ref->inode->i_dev == ref->dev &&
			    ref->inode->i_num == ref->number &&
			    ref->inode->i_generation == ref->generation)
				IN_MARKCLEAN(ref->inode);
		}
		journal_inode_count = 0;
	}
	if (journal_state != MFS4_JSTATE_EMPTY) {
		journal_state = MFS4_JSTATE_FAILED_RO;
		superblock.s_rd_only = 1;
		journal_block_delta = 0;
		return EIO;
	}
	if (journal_block_delta != 0) {
		if (journal_block_delta > 0)
			used_zones += (zone_t)journal_block_delta;
		else if (used_zones >= (zone_t)-journal_block_delta)
			used_zones -= (zone_t)-journal_block_delta;
		else {
			superblock.s_rd_only = 1;
			journal_state = MFS4_JSTATE_FAILED_RO;
			journal_block_delta = 0;
			return EIO;
		}
		lmfs_change_blockusage((int)journal_block_delta);
	}
	journal_block_delta = 0;
	return OK;
}

void
mfs4_tx_abort(void)
{
	int r;

	mfs4_journal_tx_abort(&journal_tx);
	journal_block_delta = 0;
	r = mfs4_restore_inode_refs();
	if (r != OK) {
		superblock.s_rd_only = 1;
		journal_state = MFS4_JSTATE_FAILED_RO;
	}
}

int
mfs4_journal_sync(void)
{
	if (superblock.s_version != V4)
		return EINVAL;
	if (journal_tx.active)
		return EBUSY;
	/* A true RO mount cannot have dirtied data; fail-closed RW mounts can. */
	if (superblock.s_rd_only && journal_open_readonly)
		return OK;
	return mfs4_jio_flush(&superblock);
}

static void
mfs4_journal_perf_report(void)
{
	struct mfs4_journal_counters counters;
	unsigned int i;

	mfs4_journal_get_counters(&counters);
	printf("MFS4_PERF,version=1,hz=%lu,tx_begin=%lu,tx_begin_cached=%lu,"
	    "commit_record_reads=%lu,tx_commit=%lu,tx_commit_ok=%lu,"
	    "tx_commit_barrier_ok=%lu,tx_abort=%lu,journal_bytes=%lu,"
	    "lmfs_flush_ticks=%lu,device_flush_ticks=%lu,recovery_ticks=%lu,"
	    "write_chunks=%lu,write_chunk_bytes=%lu,write_chunk_barriers=%lu,"
	    "barrier_B1=%lu,barrier_B2=%lu,barrier_B3=%lu,barrier_B4=%lu\n",
	    (unsigned long)sys_hz(),
	    (unsigned long)counters.tx_begin_count,
	    (unsigned long)counters.tx_begin_cached_count,
	    (unsigned long)counters.commit_record_read_count,
	    (unsigned long)counters.tx_commit_count,
	    (unsigned long)counters.tx_commit_success_count,
	    (unsigned long)counters.tx_commit_barrier_success_count,
	    (unsigned long)counters.tx_abort_count,
	    (unsigned long)counters.journal_bytes_written,
	    (unsigned long)counters.lmfs_flush_ticks,
	    (unsigned long)counters.device_flush_ticks,
	    (unsigned long)counters.recovery_ticks,
	    (unsigned long)counters.write_chunk_count,
	    (unsigned long)counters.write_chunk_bytes,
	    (unsigned long)counters.write_chunk_barrier_count,
	    (unsigned long)counters.barrier_flush_count[0],
	    (unsigned long)counters.barrier_flush_count[1],
	    (unsigned long)counters.barrier_flush_count[2],
	    (unsigned long)counters.barrier_flush_count[3]);
	for (i = 0; i <= MFS4_JOURNAL_MAX_IMAGES; i++) {
		if (counters.image_count_histogram[i] != 0)
			printf("MFS4_PERF_IMAGE,bucket=%u,count=%lu\n", i,
			    (unsigned long)counters.image_count_histogram[i]);
	}
	for (i = 0; i < MFS4_WRITE_CHUNK_HISTOGRAM_BUCKETS; i++) {
		if (counters.write_chunk_histogram[i] != 0)
			printf("MFS4_PERF_CHUNK,bucket=%u,count=%lu\n", i,
			    (unsigned long)counters.write_chunk_histogram[i]);
	}
}

int
mfs4_journal_unmount(void)
{
	int r;

	if (superblock.s_version != V4 || superblock.s_rd_only)
		return EINVAL;
	if (journal_state != MFS4_JSTATE_EMPTY)
		return EIO;
	if ((r = mfs4_orphan_check_empty()) != OK)
		return r;
	if ((r = mfs4_journal_sync()) != OK)
		return r;
	r = mfs4_journal_set_clean(1);
	if (r == OK)
		mfs4_journal_perf_report();
	return r;
}

int
mfs4_journal_mark_dirty(void)
{
	if (superblock.s_version != V4 || superblock.s_rd_only)
		return EINVAL;
	return mfs4_journal_set_clean(0);
}
