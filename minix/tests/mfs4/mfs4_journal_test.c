#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <minix/mfs4_disk.h>
#include "mfs4_journal.h"

#define TEST_BLOCKS 256U

struct memory_disk {
	uint8_t working[TEST_BLOCKS][MFS4_BLOCK_SIZE];
	uint8_t durable[TEST_BLOCKS][MFS4_BLOCK_SIZE];
	int flush_count;
	int fail_flush_at;
	int fail_flush_persists;
	int inspect_first_flush;
	int first_flush_saw_ordered_data;
	int first_flush_saw_header;
	int first_flush_saw_image;
	uint64_t fail_write_block;
	int fail_write_occurrence;
	int fail_write_seen;
	int fail_closed;
	int fail_commit_record_read;
	uint64_t commit_record_reads;
	enum mfs4_journal_runtime_state *state_observer;
	enum mfs4_journal_runtime_state state_at_flush[4];
};

static int
disk_read(void *cookie, uint64_t block, void *data)
{
	struct memory_disk *disk = cookie;

	if (block >= TEST_BLOCKS)
		return EIO;
	if (block == MFS4_JOURNAL_COMMIT_BLOCK) {
		disk->commit_record_reads++;
		if (disk->fail_commit_record_read)
			return EIO;
	}
	memcpy(data, disk->working[block], MFS4_BLOCK_SIZE);
	return 0;
}

static int
disk_write(void *cookie, uint64_t block, const void *data)
{
	struct memory_disk *disk = cookie;

	if (block >= TEST_BLOCKS)
		return EIO;
	if (block == disk->fail_write_block) {
		disk->fail_write_seen++;
		if (disk->fail_write_occurrence == 0 ||
		    disk->fail_write_seen == disk->fail_write_occurrence)
			return EIO;
	}
	memcpy(disk->working[block], data, MFS4_BLOCK_SIZE);
	return 0;
}

static int
disk_flush(void *cookie)
{
	struct memory_disk *disk = cookie;

	disk->flush_count++;
	if (disk->state_observer != NULL && disk->flush_count <= 4)
		disk->state_at_flush[disk->flush_count - 1] =
		    *disk->state_observer;
	if (disk->inspect_first_flush && disk->flush_count == 1) {
		disk->first_flush_saw_ordered_data =
		    memcmp(disk->working[80], "ordered-data", 12) == 0;
		disk->first_flush_saw_header =
		    memcmp(disk->working[MFS4_JOURNAL_HEADER_BLOCK],
		    MFS4_JOURNAL_HEADER_MAGIC, 8) == 0;
		disk->first_flush_saw_image =
		    memcmp(disk->working[MFS4_JOURNAL_IMAGES_START],
		    "namespace-v1", 12) == 0;
	}
	if (disk->fail_flush_at != 0 &&
	    disk->flush_count == disk->fail_flush_at) {
		/* Model a failed flush whose persistence result is uncertain. */
		if (disk->fail_flush_persists)
			memcpy(disk->durable, disk->working,
			    sizeof(disk->working));
		return EIO;
	}
	memcpy(disk->durable, disk->working, sizeof(disk->working));
	return 0;
}

static void
disk_fail_closed(void *cookie)
{
	struct memory_disk *disk = cookie;

	disk->fail_closed = 1;
}

static struct mfs4_journal_io
make_io(struct memory_disk *disk)
{
	struct mfs4_journal_io io;

	memset(&io, 0, sizeof(io));
	io.cookie = disk;
	io.geometry.total_blocks = TEST_BLOCKS;
	io.geometry.imap_start = 68;
	io.geometry.imap_blocks = 1;
	io.geometry.zmap_start = 69;
	io.geometry.zmap_blocks = 1;
	io.geometry.inode_table_start = 70;
	io.geometry.inode_table_blocks = 2;
	io.geometry.state_block = 72;
	io.geometry.data_start = 73;
	io.geometry.backup_block = TEST_BLOCKS - 1;
	io.geometry.volume_generation = 0x12345678;
	io.read_block = disk_read;
	io.write_block = disk_write;
	io.flush = disk_flush;
	io.fail_closed = disk_fail_closed;
	return io;
}

static void
simulate_crash(struct memory_disk *disk)
{
	memcpy(disk->working, disk->durable, sizeof(disk->working));
	disk->flush_count = 0;
	disk->fail_flush_at = 0;
	disk->fail_flush_persists = 0;
	disk->inspect_first_flush = 0;
	disk->first_flush_saw_ordered_data = 0;
	disk->first_flush_saw_header = 0;
	disk->first_flush_saw_image = 0;
	disk->state_observer = NULL;
	memset(disk->state_at_flush, 0, sizeof(disk->state_at_flush));
	disk->fail_commit_record_read = 0;
	disk->fail_write_block = UINT64_MAX;
	disk->fail_write_occurrence = 0;
	disk->fail_write_seen = 0;
	disk->fail_closed = 0;
}

static void
test_committed_transaction(void)
{
	struct memory_disk disk;
	struct mfs4_journal_io io;
	struct mfs4_journal_tx tx;
	uint8_t *image;
	uint32_t i;
	enum mfs4_journal_runtime_state state;

	memset(&disk, 0, sizeof(disk));
	disk.fail_write_block = UINT64_MAX;
	memcpy(disk.working[80], "ordered-data", 12);
	disk.inspect_first_flush = 1;
	state = MFS4_JSTATE_EMPTY;
	disk.state_observer = &state;
	io = make_io(&disk);
	assert(mfs4_journal_tx_begin_cached(&tx, &io, 9, &state) == 0);
	assert(mfs4_journal_tx_get_meta(&tx, 73, MFS4_JMETA_DIRECTORY,
	    &image) == 0);
	memcpy(image, "namespace-v1", 12);
	assert(mfs4_journal_tx_commit(&tx) == 0);
	assert(memcmp(disk.durable[73], "namespace-v1", 12) == 0);
	assert(memcmp(disk.durable[80], "ordered-data", 12) == 0);
	assert(disk.first_flush_saw_ordered_data);
	assert(disk.first_flush_saw_header);
	assert(disk.first_flush_saw_image);
	assert(mfs4_journal_pending(&io) == 0);
	assert(mfs4_journal_replay(&io) == 0);
	/* State stays EMPTY through B2 submission, then COMMITTED through B4. */
	assert(disk.state_at_flush[0] == MFS4_JSTATE_EMPTY);
	assert(disk.state_at_flush[1] == MFS4_JSTATE_EMPTY);
	assert(disk.state_at_flush[2] == MFS4_JSTATE_COMMITTED);
	assert(disk.state_at_flush[3] == MFS4_JSTATE_COMMITTED);
	assert(state == MFS4_JSTATE_EMPTY);
	/* B1 (data + journal), B2 (commit), B3 (home), B4 (clear). */
	assert(disk.flush_count == 4);
	for (i = 0; i < MFS4_BLOCK_SIZE; i++) {
		if (i >= 12)
			assert(disk.durable[73][i] == 0);
	}
}

static void
test_uncommitted_images_are_ignored(void)
{
	struct memory_disk disk;
	struct mfs4_journal_io io;
	struct mfs4_journal_tx tx;
	enum mfs4_journal_runtime_state state;
	uint8_t *image;

	memset(&disk, 0, sizeof(disk));
	disk.fail_write_block = UINT64_MAX;
	state = MFS4_JSTATE_EMPTY;
	io = make_io(&disk);
	assert(mfs4_journal_tx_begin_cached(&tx, &io, 10, &state) == 0);
	assert(mfs4_journal_tx_get_meta(&tx, 74, MFS4_JMETA_INDIRECT,
	    &image) == 0);
	memcpy(image, "must-not-reach-home", 19);
	/* Combined data + Header/Image barrier fails before the commit record. */
	disk.fail_flush_at = 1;
	assert(mfs4_journal_tx_commit(&tx) == EIO);
	assert(state == MFS4_JSTATE_EMPTY);
	assert(disk.fail_closed == 0);
	simulate_crash(&disk);
	assert(mfs4_journal_replay(&io) == 0);
	assert(memcmp(disk.working[74], "must-not-reach-home", 19) != 0);
	assert(mfs4_journal_pending(&io) == 0);
}

/*
 * B2 is an uncertain commit point: an error can be reported even when the
 * commit record reached stable media. Recovery must decide from disk state.
 */
static void
test_commit_barrier_failure_may_have_persisted(void)
{
	struct memory_disk disk;
	struct mfs4_journal_io io;
	struct mfs4_journal_tx tx;
	enum mfs4_journal_runtime_state state;
	uint8_t *image;

	memset(&disk, 0, sizeof(disk));
	disk.fail_write_block = UINT64_MAX;
	disk.fail_flush_at = 2;
	disk.fail_flush_persists = 1;
	state = MFS4_JSTATE_EMPTY;
	io = make_io(&disk);
	assert(mfs4_journal_tx_begin_cached(&tx, &io, 15, &state) == 0);
	assert(mfs4_journal_tx_get_meta(&tx, 77, MFS4_JMETA_DIRECTORY,
	    &image) == 0);
	memcpy(image, "b2-may-be-durable", 17);
	assert(mfs4_journal_tx_commit(&tx) == EIO);
	assert(state == MFS4_JSTATE_FAILED_RO);
	assert(disk.fail_closed == 1);
	simulate_crash(&disk);
	assert(mfs4_journal_pending(&io) == 1);
	assert(mfs4_journal_replay(&io) == 0);
	assert(memcmp(disk.working[77], "b2-may-be-durable", 17) == 0);
	assert(mfs4_journal_pending(&io) == 0);
}

/* A failed B3 must leave the committed record available for redo replay. */
static void
test_home_flush_failure_replays(void)
{
	struct memory_disk disk;
	struct mfs4_journal_io io;
	struct mfs4_journal_tx tx;
	uint8_t *image;

	memset(&disk, 0, sizeof(disk));
	disk.fail_write_block = UINT64_MAX;
	disk.fail_flush_at = 3;
	io = make_io(&disk);
	assert(mfs4_journal_tx_begin(&tx, &io, 16) == 0);
	assert(mfs4_journal_tx_get_meta(&tx, 78, MFS4_JMETA_DIRECTORY,
	    &image) == 0);
	memcpy(image, "b3-must-replay", 14);
	assert(mfs4_journal_tx_commit(&tx) == EIO);
	assert(disk.fail_closed == 1);
	simulate_crash(&disk);
	assert(mfs4_journal_pending(&io) == 1);
	assert(mfs4_journal_replay(&io) == 0);
	assert(memcmp(disk.working[78], "b3-must-replay", 14) == 0);
	assert(mfs4_journal_pending(&io) == 0);
}

/* A failed B4 must not be treated as an empty journal. */
static void
test_clear_flush_failure_replays(void)
{
	struct memory_disk disk;
	struct mfs4_journal_io io;
	struct mfs4_journal_tx tx;
	enum mfs4_journal_runtime_state state;
	uint8_t *image;

	memset(&disk, 0, sizeof(disk));
	disk.fail_write_block = UINT64_MAX;
	disk.fail_flush_at = 4;
	state = MFS4_JSTATE_EMPTY;
	io = make_io(&disk);
	assert(mfs4_journal_tx_begin_cached(&tx, &io, 17, &state) == 0);
	assert(mfs4_journal_tx_get_meta(&tx, 79, MFS4_JMETA_DIRECTORY,
	    &image) == 0);
	memcpy(image, "b4-clear-not-durable", 20);
	assert(mfs4_journal_tx_commit(&tx) == EIO);
	assert(state == MFS4_JSTATE_FAILED_RO);
	assert(disk.fail_closed == 1);
	simulate_crash(&disk);
	assert(mfs4_journal_pending(&io) == 1);
	assert(mfs4_journal_replay(&io) == 0);
	assert(memcmp(disk.working[79], "b4-clear-not-durable", 20) == 0);
	assert(mfs4_journal_pending(&io) == 0);
}

static void
test_commit_record_replays_after_home_write_failure(void)
{
	struct memory_disk disk;
	struct mfs4_journal_io io;
	struct mfs4_journal_tx tx;
	uint8_t *image;

	memset(&disk, 0, sizeof(disk));
	disk.fail_write_block = 73;
	disk.fail_write_occurrence = 1;
	io = make_io(&disk);
	assert(mfs4_journal_tx_begin(&tx, &io, 11) == 0);
	assert(mfs4_journal_tx_get_meta(&tx, 73, MFS4_JMETA_DIRECTORY,
	    &image) == 0);
	memcpy(image, "replay-is-idempotent", 20);
	assert(mfs4_journal_tx_commit(&tx) == EIO);
	assert(disk.fail_closed == 1);
	assert(mfs4_journal_pending(&io) == 1);
	simulate_crash(&disk);
	assert(mfs4_journal_pending(&io) == 1);
	assert(mfs4_journal_replay(&io) == 0);
	assert(memcmp(disk.working[73], "replay-is-idempotent", 20) == 0);
	assert(mfs4_journal_pending(&io) == 0);
}

static void
test_replay_after_home_flush_before_clear(void)
{
	struct memory_disk disk;
	struct mfs4_journal_io io;
	struct mfs4_journal_tx tx;
	uint8_t *image;

	memset(&disk, 0, sizeof(disk));
	disk.fail_write_block = MFS4_JOURNAL_COMMIT_BLOCK;
	disk.fail_write_occurrence = 2; /* first write commits; second clears */
	io = make_io(&disk);
	assert(mfs4_journal_tx_begin(&tx, &io, 12) == 0);
	assert(mfs4_journal_tx_get_meta(&tx, 75, MFS4_JMETA_XATTR,
	    &image) == 0);
	memcpy(image, "home-already-updated", 20);
	assert(mfs4_journal_tx_commit(&tx) == EIO);
	assert(memcmp(disk.durable[75], "home-already-updated", 20) == 0);
	assert(mfs4_journal_pending(&io) == 1);
	simulate_crash(&disk);
	assert(mfs4_journal_replay(&io) == 0);
	assert(memcmp(disk.durable[75], "home-already-updated", 20) == 0);
	assert(mfs4_journal_pending(&io) == 0);
}

static void
test_corrupt_image_rejected_before_home_write(void)
{
	struct memory_disk disk;
	struct mfs4_journal_io io;
	struct mfs4_journal_tx tx;
	uint8_t *image;
	uint8_t before[MFS4_BLOCK_SIZE];

	memset(&disk, 0, sizeof(disk));
	disk.fail_write_block = 76; /* retain the committed transaction */
	io = make_io(&disk);
	assert(mfs4_journal_tx_begin(&tx, &io, 13) == 0);
	assert(mfs4_journal_tx_get_meta(&tx, 76, MFS4_JMETA_DIRECTORY,
	    &image) == 0);
	memcpy(image, "integrity-check", 15);
	assert(mfs4_journal_tx_commit(&tx) == EIO);
	memcpy(before, disk.durable[76], sizeof(before));
	simulate_crash(&disk);
	disk.working[MFS4_JOURNAL_IMAGES_START][40] ^= 0x80;
	assert(disk_flush(&disk) == 0);
	simulate_crash(&disk);
	assert(mfs4_journal_replay(&io) == EIO);
	assert(memcmp(disk.working[76], before, sizeof(before)) == 0);
	assert(mfs4_journal_pending(&io) == 1);
}

static void
test_journal_runtime_state_cache(void)
{
	struct memory_disk disk;
	struct mfs4_journal_io io;
	struct mfs4_journal_tx tx;
	struct mfs4_journal_counters counters;
	enum mfs4_journal_runtime_state state;
	uint64_t reads_after_mount;

	memset(&disk, 0, sizeof(disk));
	disk.fail_write_block = UINT64_MAX;
	io = make_io(&disk);
	state = MFS4_JSTATE_UNKNOWN;
	assert(mfs4_journal_mount_scan(&io, &state) == 0);
	assert(state == MFS4_JSTATE_EMPTY);
	assert(disk.commit_record_reads == 1);

	/*
	 * Once mount has established EMPTY, transaction begin is a pure
	 * in-memory state check. Several begins must not reread block 67.
	 */
	reads_after_mount = disk.commit_record_reads;
	mfs4_journal_reset_counters();
	assert(mfs4_journal_tx_begin_cached(&tx, &io, 30, &state) == 0);
	mfs4_journal_tx_abort(&tx);
	assert(mfs4_journal_tx_begin_cached(&tx, &io, 31, &state) == 0);
	mfs4_journal_tx_abort(&tx);
	assert(mfs4_journal_tx_begin_cached(&tx, &io, 32, &state) == 0);
	mfs4_journal_tx_abort(&tx);
	mfs4_journal_get_counters(&counters);
	assert(counters.tx_begin_count == 3);
	assert(counters.tx_begin_cached_count == 3);
	assert(counters.commit_record_read_count == 0);
	assert(disk.commit_record_reads == reads_after_mount);
	assert(mfs4_journal_tx_begin(&tx, &io, 33) == 0);
	mfs4_journal_tx_abort(&tx);
	mfs4_journal_get_counters(&counters);
	assert(counters.commit_record_read_count == 1);
	assert(disk.commit_record_reads == reads_after_mount + 1);

	/* UNKNOWN/COMMITTED/FAILED_RO all reject the cached fast path. */
	state = MFS4_JSTATE_UNKNOWN;
	assert(mfs4_journal_tx_begin_cached(&tx, &io, 34, &state) == EIO);
	state = MFS4_JSTATE_COMMITTED;
	assert(mfs4_journal_tx_begin_cached(&tx, &io, 35, &state) == EBUSY);
	state = MFS4_JSTATE_FAILED_RO;
	assert(mfs4_journal_tx_begin_cached(&tx, &io, 36, &state) == EROFS);
}

static void
test_journal_mount_scan_error_fails_closed(void)
{
	struct memory_disk disk;
	struct mfs4_journal_io io;
	enum mfs4_journal_runtime_state state;

	memset(&disk, 0, sizeof(disk));
	disk.fail_write_block = UINT64_MAX;
	disk.fail_commit_record_read = 1;
	io = make_io(&disk);
	state = MFS4_JSTATE_UNKNOWN;
	assert(mfs4_journal_mount_scan(&io, &state) == EIO);
	assert(state == MFS4_JSTATE_FAILED_RO);
}

static void
test_journal_mount_recovery_state_transitions(void)
{
	struct memory_disk disk;
	struct mfs4_journal_io io;
	struct mfs4_journal_tx tx;
	enum mfs4_journal_runtime_state state;
	uint8_t *image;

	memset(&disk, 0, sizeof(disk));
	disk.fail_write_block = UINT64_MAX;
	io = make_io(&disk);
	state = MFS4_JSTATE_UNKNOWN;
	assert(mfs4_journal_mount_scan(&io, &state) == 0);
	assert(state == MFS4_JSTATE_EMPTY);

	/* Leave a B2-committed transaction for the next mount to discover. */
	assert(mfs4_journal_tx_begin_cached(&tx, &io, 37, &state) == 0);
	assert(mfs4_journal_tx_get_meta(&tx, 73, MFS4_JMETA_DIRECTORY,
	    &image) == 0);
	memcpy(image, "restart-replays", 15);
	disk.fail_flush_at = 3; /* B3 fails after B2 became durable. */
	assert(mfs4_journal_tx_commit(&tx) == EIO);
	assert(state == MFS4_JSTATE_FAILED_RO);
	assert(disk.fail_closed == 1);

	/* A restarted server must discard the volatile state and rescan disk. */
	simulate_crash(&disk);
	state = MFS4_JSTATE_UNKNOWN;
	assert(mfs4_journal_mount_scan(&io, &state) == 0);
	assert(state == MFS4_JSTATE_COMMITTED);
	assert(mfs4_journal_mount_replay(&io, &state) == 0);
	assert(state == MFS4_JSTATE_EMPTY);
	assert(memcmp(disk.working[73], "restart-replays", 15) == 0);

	/* A new transaction is admitted only after replay's clear flush. */
	assert(mfs4_journal_tx_begin_cached(&tx, &io, 38, &state) == 0);
	mfs4_journal_tx_abort(&tx);
	assert(state == MFS4_JSTATE_EMPTY);
}



static void
test_phase5_performance_counters(void)
{
	struct memory_disk disk;
	struct mfs4_journal_io io;
	struct mfs4_journal_tx tx;
	struct mfs4_journal_counters counters;
	uint8_t *image;

	memset(&disk, 0, sizeof(disk));
	disk.fail_write_block = UINT64_MAX;
	io = make_io(&disk);
	mfs4_journal_reset_counters();

	assert(mfs4_journal_tx_begin(&tx, &io, 90) == 0);
	assert(mfs4_journal_tx_get_meta(&tx, 73,
	    MFS4_JMETA_DIRECTORY, &image) == 0);
	memcpy(image, "phase5-counter", 14);
	assert(mfs4_journal_tx_commit(&tx) == 0);

	/* The caller reports the committed chunk immediately after commit. */
	mfs4_journal_note_write_chunk(256U * 1024U);
	mfs4_journal_get_counters(&counters);

	assert(counters.tx_begin_count == 1);
	assert(counters.commit_record_read_count == 1);
	assert(counters.tx_commit_count == 1);
	assert(counters.tx_commit_success_count == 1);
	assert(counters.tx_commit_barrier_success_count == 1);
	assert(counters.tx_abort_count == 0);
	assert(counters.image_count_histogram[1] == 1);
	assert(counters.barrier_flush_count[0] == 1);
	assert(counters.barrier_flush_count[1] == 1);
	assert(counters.barrier_flush_count[2] == 1);
	assert(counters.barrier_flush_count[3] == 1);
	assert(counters.journal_bytes_written == 4U * MFS4_BLOCK_SIZE);
	assert(counters.write_chunk_count == 1);
	assert(counters.write_chunk_bytes == 256U * 1024U);
	assert(counters.write_chunk_histogram[3] == 1);
	assert(counters.write_chunk_barrier_count == 4);
	assert(disk.flush_count == 4);
}

static void
test_phase4_crash_at_each_barrier(void)
{
	int barrier;

	for (barrier = 1; barrier <= 4; barrier++) {
		struct memory_disk disk;
		struct mfs4_journal_io io;
		struct mfs4_journal_tx tx;
		enum mfs4_journal_runtime_state state;
		uint8_t *image;
		const char payload[] = "phase4-crash-recovery";

		memset(&disk, 0, sizeof(disk));
		disk.fail_write_block = UINT64_MAX;
		io = make_io(&disk);
		state = MFS4_JSTATE_UNKNOWN;
		assert(mfs4_journal_mount_scan(&io, &state) == 0);
		assert(state == MFS4_JSTATE_EMPTY);
		assert(mfs4_journal_tx_begin_cached(&tx, &io,
		    100 + (uint64_t)barrier, &state) == 0);
		assert(mfs4_journal_tx_get_meta(&tx, 81,
		    MFS4_JMETA_DIRECTORY, &image) == 0);
		memcpy(image, payload, sizeof(payload));

		/* B2 may report an error even when its commit record persisted. */
		disk.fail_flush_at = barrier;
		disk.fail_flush_persists = barrier == 2;
		assert(mfs4_journal_tx_commit(&tx) == EIO);
		if (barrier == 1)
			assert(state == MFS4_JSTATE_EMPTY);
		else
			assert(state == MFS4_JSTATE_FAILED_RO);

		/* A reboot loses volatile writes and forces a fresh mount scan. */
		simulate_crash(&disk);
		state = MFS4_JSTATE_UNKNOWN;
		assert(mfs4_journal_mount_scan(&io, &state) == 0);
		if (barrier == 1) {
			assert(state == MFS4_JSTATE_EMPTY);
			assert(memcmp(disk.working[81], payload,
			    sizeof(payload)) != 0);
		} else {
			assert(state == MFS4_JSTATE_COMMITTED);
			assert(mfs4_journal_mount_replay(&io, &state) == 0);
			assert(state == MFS4_JSTATE_EMPTY);
			assert(memcmp(disk.working[81], payload,
			    sizeof(payload)) == 0);
		}
		assert(mfs4_journal_pending(&io) == 0);
	}
}

static void
test_phase4_crash_at_barrier_writes(void)
{
	int boundary;

	for (boundary = 1; boundary <= 4; boundary++) {
		struct memory_disk disk;
		struct mfs4_journal_io io;
		struct mfs4_journal_tx tx;
		enum mfs4_journal_runtime_state state;
		uint8_t *image;
		const char payload[] = "phase4-write-fault";

		memset(&disk, 0, sizeof(disk));
		disk.fail_write_block = boundary == 1 ?
		    MFS4_JOURNAL_HEADER_BLOCK :
		    boundary == 2 || boundary == 4 ?
		    MFS4_JOURNAL_COMMIT_BLOCK : 81;
		disk.fail_write_occurrence = boundary == 4 ? 2 : 1;
		io = make_io(&disk);
		state = MFS4_JSTATE_UNKNOWN;
		assert(mfs4_journal_mount_scan(&io, &state) == 0);
		assert(state == MFS4_JSTATE_EMPTY);
		assert(mfs4_journal_tx_begin_cached(&tx, &io,
		    110 + (uint64_t)boundary, &state) == 0);
		assert(mfs4_journal_tx_get_meta(&tx, 81,
		    MFS4_JMETA_DIRECTORY, &image) == 0);
		memcpy(image, payload, sizeof(payload));
		assert(mfs4_journal_tx_commit(&tx) == EIO);
		if (boundary == 1)
			assert(state == MFS4_JSTATE_EMPTY);
		else
			assert(state == MFS4_JSTATE_FAILED_RO);

		simulate_crash(&disk);
		state = MFS4_JSTATE_UNKNOWN;
		assert(mfs4_journal_mount_scan(&io, &state) == 0);
		if (boundary <= 2) {
			/* Header or Commit Record write never reached a commit point. */
			assert(state == MFS4_JSTATE_EMPTY);
			assert(memcmp(disk.working[81], payload,
			    sizeof(payload)) != 0);
		} else {
			/* A B3 home-write or B4 clear-write error must redo on mount. */
			assert(state == MFS4_JSTATE_COMMITTED);
			assert(mfs4_journal_mount_replay(&io, &state) == 0);
			assert(state == MFS4_JSTATE_EMPTY);
			assert(memcmp(disk.working[81], payload,
			    sizeof(payload)) == 0);
		}
		assert(mfs4_journal_pending(&io) == 0);
	}
}

static void
test_write_chunk_and_image_soft_budget(void)
{
	assert(mfs4_write_tx_chunk_size(0) == 0);
	assert(mfs4_write_tx_chunk_size(32U * 1024U) == 32U * 1024U);
	assert(mfs4_write_tx_chunk_size(64U * 1024U) == 64U * 1024U);
	assert(mfs4_write_tx_chunk_size(128U * 1024U) == 128U * 1024U);
	assert(mfs4_write_tx_chunk_size(256U * 1024U) ==
	    256U * 1024U);
	assert(mfs4_write_tx_chunk_size(256U * 1024U + 1U) ==
	    256U * 1024U);

	assert(!mfs4_tx_image_budget_reached(0));
	assert(!mfs4_tx_image_budget_reached(47));
	assert(mfs4_tx_image_budget_reached(48));
	assert(mfs4_tx_image_budget_reached(64));
}

static void
test_dedup_limit_and_ranges(void)
{
	struct memory_disk disk;
	struct mfs4_journal_io io;
	struct mfs4_journal_tx tx;
	uint8_t *first, *again, *image;
	uint32_t i;

	memset(&disk, 0, sizeof(disk));
	disk.fail_write_block = UINT64_MAX;
	io = make_io(&disk);
	assert(mfs4_journal_tx_begin(&tx, &io, 14) == 0);
	assert(mfs4_journal_tx_get_meta(&tx, 73, MFS4_JMETA_INDIRECT,
	    &first) == 0);
	assert(mfs4_journal_tx_get_meta(&tx, 73, MFS4_JMETA_INDIRECT,
	    &again) == 0);
	assert(first == again && tx.count == 1);
	assert(mfs4_journal_tx_get_meta(&tx, 73, MFS4_JMETA_DIRECTORY,
	    &image) == EINVAL);
	assert(mfs4_journal_tx_get_meta(&tx, 2, MFS4_JMETA_DIRECTORY,
	    &image) == EINVAL);
	for (i = 1; i < MFS4_TX_SOFT_IMAGE_LIMIT - 1; i++)
		assert(mfs4_journal_tx_get_meta(&tx, 73 + i,
		    MFS4_JMETA_INDIRECT, &image) == 0);
	assert(tx.count == MFS4_TX_SOFT_IMAGE_LIMIT - 1);
	assert(!mfs4_tx_image_budget_reached(tx.count));

	/* The 48th unique image is within the journal hard limit but stops
	 * the write loop before another logical block is processed.
	 */
	assert(mfs4_journal_tx_get_meta(&tx, 73 + i,
	    MFS4_JMETA_INDIRECT, &image) == 0);
	assert(tx.count == MFS4_TX_SOFT_IMAGE_LIMIT);
	assert(mfs4_tx_image_budget_reached(tx.count));
	i++;

	for (; i < MFS4_JOURNAL_MAX_IMAGES; i++)
		assert(mfs4_journal_tx_get_meta(&tx, 73 + i,
		    MFS4_JMETA_INDIRECT, &image) == 0);
	assert(tx.count == MFS4_JOURNAL_MAX_IMAGES);
	assert(mfs4_journal_tx_get_meta(&tx, 73 + i,
	    MFS4_JMETA_INDIRECT, &image) == E2BIG);
	mfs4_journal_tx_abort(&tx);
}

int
main(void)
{
	test_committed_transaction();
	test_uncommitted_images_are_ignored();
	test_commit_barrier_failure_may_have_persisted();
	test_home_flush_failure_replays();
	test_clear_flush_failure_replays();
	test_commit_record_replays_after_home_write_failure();
	test_replay_after_home_flush_before_clear();
	test_corrupt_image_rejected_before_home_write();
	test_journal_runtime_state_cache();
	test_journal_mount_scan_error_fails_closed();
	test_journal_mount_recovery_state_transitions();
	test_phase4_crash_at_each_barrier();
	test_phase4_crash_at_barrier_writes();
	test_phase5_performance_counters();
	test_write_chunk_and_image_soft_budget();
	test_dedup_limit_and_ranges();
	puts("mfs4_journal_test: all tests passed");
	return 0;
}
