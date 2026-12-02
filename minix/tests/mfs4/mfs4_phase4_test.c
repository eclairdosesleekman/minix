#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <minix/mfs4_disk.h>
#include "mfs4_journal.h"
#include "mfs4_orphan_core.h"

#define TEST_BLOCKS 256U
#define TEST_GENERATION 0x12345678ULL
#define TEST_INODES 128U
#define HOME_BLOCK 73U
#define TEST_ORPHAN_HEAD 7U

/*
 * Two copies model volatile device state and durable media.  A failed flush
 * can either persist every submitted write or persist none of them, modelling
 * the uncertainty that the journal must tolerate at each barrier.
 */
struct phase4_device {
	uint8_t working[TEST_BLOCKS][MFS4_BLOCK_SIZE];
	uint8_t durable[TEST_BLOCKS][MFS4_BLOCK_SIZE];
	unsigned int flush_count;
	unsigned int fail_flush_at;
	int fail_flush_persists;
	int unsupported_flush;
	uint64_t fail_write_block;
	unsigned int fail_write_at;
	unsigned int writes_to_block;
	int fail_closed;
};

static struct phase4_device device;
static struct mfs4_journal_tx tx;

static int
device_read(void *cookie, uint64_t block, void *data)
{
	struct phase4_device *d = cookie;

	if (block >= TEST_BLOCKS)
		return EIO;
	memcpy(data, d->working[block], MFS4_BLOCK_SIZE);
	return 0;
}

static int
device_write(void *cookie, uint64_t block, const void *data)
{
	struct phase4_device *d = cookie;

	if (block >= TEST_BLOCKS)
		return EIO;
	if (block == d->fail_write_block) {
		d->writes_to_block++;
		if (d->fail_write_at == 0 ||
		    d->writes_to_block == d->fail_write_at)
			return EIO;
	}
	memcpy(d->working[block], data, MFS4_BLOCK_SIZE);
	return 0;
}

static int
device_flush(void *cookie)
{
	struct phase4_device *d = cookie;

	d->flush_count++;
	if (d->unsupported_flush)
		return EOPNOTSUPP;
	if (d->fail_flush_at != 0 &&
	    d->flush_count == d->fail_flush_at) {
		if (d->fail_flush_persists)
			memcpy(d->durable, d->working, sizeof(d->working));
		return EIO;
	}
	memcpy(d->durable, d->working, sizeof(d->working));
	return 0;
}

static void
device_fail_closed(void *cookie)
{
	struct phase4_device *d = cookie;

	d->fail_closed = 1;
}

static struct mfs4_journal_io
make_io(void)
{
	struct mfs4_journal_io io;

	memset(&io, 0, sizeof(io));
	io.cookie = &device;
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
	io.geometry.volume_generation = TEST_GENERATION;
	io.read_block = device_read;
	io.write_block = device_write;
	io.flush = device_flush;
	io.fail_closed = device_fail_closed;
	return io;
}

static void
init_state_block(uint8_t state[MFS4_BLOCK_SIZE])
{
	memset(state, 0, MFS4_BLOCK_SIZE);
	memcpy(state, MFS4_STATE_MAGIC, 4);
	mfs4_put_le32(state + 4, MFS4_STATE_VERSION);
	mfs4_put_le32(state + MFS4_STATE_FLAGS, MFS4_STATE_CLEAN);
	mfs4_put_le64(state + MFS4_STATE_GENERATION, TEST_GENERATION);
	mfs4_put_le32(state + MFS4_STATE_CRC32C,
	    mfs4_crc32c(state, MFS4_STATE_CRC32C));
}

static void
init_device(void)
{
	memset(&device, 0, sizeof(device));
	device.fail_write_block = UINT64_MAX;
	memcpy(device.working[HOME_BLOCK], "home-before", 11);
	init_state_block(device.working[72]);
	memcpy(device.durable, device.working, sizeof(device.working));
}

static void
simulate_crash(void)
{
	memcpy(device.working, device.durable, sizeof(device.working));
	device.flush_count = 0;
	device.fail_flush_at = 0;
	device.fail_flush_persists = 0;
	device.unsupported_flush = 0;
	device.fail_write_block = UINT64_MAX;
	device.fail_write_at = 0;
	device.writes_to_block = 0;
	device.fail_closed = 0;
}

static void
stage_namespace_and_orphan_update(const struct mfs4_journal_io *io,
    enum mfs4_journal_runtime_state *state)
{
	uint8_t *home_image, *state_image;

	assert(mfs4_journal_tx_begin_cached(&tx, io, 1, state) == 0);
	assert(mfs4_journal_tx_get_meta(&tx, HOME_BLOCK,
	    MFS4_JMETA_DIRECTORY, &home_image) == 0);
	memset(home_image, 0, MFS4_BLOCK_SIZE);
	memcpy(home_image, "home-after", 10);

	assert(mfs4_journal_tx_get_meta(&tx, 72,
	    MFS4_JMETA_STATE, &state_image) == 0);
	assert(mfs4_orphan_state_set_head(state_image, TEST_GENERATION,
	    TEST_INODES, TEST_ORPHAN_HEAD) == 0);
}

static void
assert_recovered_state(const struct mfs4_journal_io *io,
    enum mfs4_journal_runtime_state *state, int committed)
{
	uint32_t orphan_head = UINT32_MAX;
	int r;

	*state = MFS4_JSTATE_UNKNOWN; /* Server memory is discarded on restart. */
	assert(mfs4_journal_mount_scan(io, state) == 0);
	assert(*state == (committed ? MFS4_JSTATE_COMMITTED :
	    MFS4_JSTATE_EMPTY));
	if (committed)
		assert(mfs4_journal_mount_replay(io, state) == 0);
	assert(*state == MFS4_JSTATE_EMPTY);

	assert(mfs4_journal_pending(io) == 0);
	assert(mfs4_journal_replay(io) == 0); /* A second replay is harmless. */
	assert(mfs4_orphan_state_validate(device.working[72],
	    TEST_GENERATION, TEST_INODES, &orphan_head) == 0);
	assert(orphan_head == (committed ? TEST_ORPHAN_HEAD : 0));
	if (committed)
		assert(memcmp(device.working[HOME_BLOCK], "home-after", 10) == 0);
	else
		assert(memcmp(device.working[HOME_BLOCK], "home-before", 11) == 0);

	/* Recovery completes before the next cached transaction is admitted. */
	r = mfs4_journal_tx_begin_cached(&tx, io, 2, state);
	assert(r == 0);
	mfs4_journal_tx_abort(&tx);
}

static void
test_all_barrier_flush_crash_points(void)
{
	struct mfs4_journal_io io;
	enum mfs4_journal_runtime_state state;
	unsigned int barrier, persisted;
	int committed;

	io = make_io();
	for (barrier = 1; barrier <= 4; barrier++) {
		for (persisted = 0; persisted <= 1; persisted++) {
			init_device();
			state = MFS4_JSTATE_UNKNOWN;
			assert(mfs4_journal_mount_scan(&io, &state) == 0);
			assert(state == MFS4_JSTATE_EMPTY);
			stage_namespace_and_orphan_update(&io, &state);

			device.fail_flush_at = barrier;
			device.fail_flush_persists = persisted != 0;
			assert(mfs4_journal_tx_commit(&tx) == EIO);
			if (barrier == 1) {
				assert(state == MFS4_JSTATE_EMPTY);
				assert(device.fail_closed == 0);
			} else {
				assert(state == MFS4_JSTATE_FAILED_RO);
				assert(device.fail_closed == 1);
			}

			/* B1/B2/B3/B4 failures are resolved only from stable media. */
			simulate_crash();
			committed = barrier >= 3 || (barrier == 2 && persisted);
			assert_recovered_state(&io, &state, committed);
		}
	}
}

static void
test_crash_after_b1_before_commit_record(void)
{
	struct mfs4_journal_io io;
	enum mfs4_journal_runtime_state state;

	init_device();
	io = make_io();
	state = MFS4_JSTATE_UNKNOWN;
	assert(mfs4_journal_mount_scan(&io, &state) == 0);
	stage_namespace_and_orphan_update(&io, &state);

	/* B1 completes; the Commit Record write is interrupted before any bytes. */
	device.fail_write_block = MFS4_JOURNAL_COMMIT_BLOCK;
	device.fail_write_at = 1;
	assert(mfs4_journal_tx_commit(&tx) == EIO);
	assert(state == MFS4_JSTATE_FAILED_RO);
	assert(device.flush_count == 1);

	simulate_crash();
	assert_recovered_state(&io, &state, 0);
}

static void
test_flushless_device_fails_before_commit(void)
{
	struct mfs4_journal_io io;
	enum mfs4_journal_runtime_state state;
	uint8_t *image;

	init_device();
	io = make_io();
	state = MFS4_JSTATE_UNKNOWN;
	assert(mfs4_journal_mount_scan(&io, &state) == 0);
	assert(state == MFS4_JSTATE_EMPTY);
	assert(mfs4_journal_tx_begin_cached(&tx, &io, 3, &state) == 0);
	assert(mfs4_journal_tx_get_meta(&tx, HOME_BLOCK,
	    MFS4_JMETA_DIRECTORY, &image) == 0);
	memset(image, 0, MFS4_BLOCK_SIZE);
	memcpy(image, "must-not-commit", 15);

	/* A device without a durable flush cannot pass the B1 pre-commit barrier. */
	device.unsupported_flush = 1;
	assert(mfs4_journal_tx_commit(&tx) == EIO);
	assert(state == MFS4_JSTATE_EMPTY);
	assert(device.fail_closed == 0);

	simulate_crash();
	assert_recovered_state(&io, &state, 0);
}

int
main(void)
{
	test_all_barrier_flush_crash_points();
	test_crash_after_b1_before_commit_record();
	test_flushless_device_fails_before_commit();
	puts("mfs4_phase4_test: all tests passed");
	return 0;
}
