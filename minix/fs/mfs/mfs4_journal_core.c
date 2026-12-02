/*
 * MFS4 fixed-size single-transaction redo journal.
 *
 * This file is intentionally independent of MINIX buffer-cache structures.
 * The caller supplies synchronous block read/write and durable flush hooks.
 */
#include <errno.h>
#include <string.h>
#include "mfs4_journal.h"

static struct mfs4_journal_counters journal_counters;
static uint64_t journal_last_commit_flush_count;

void
mfs4_journal_get_counters(struct mfs4_journal_counters *out)
{
	if (out != NULL)
		*out = journal_counters;
}

void
mfs4_journal_reset_counters(void)
{
	memset(&journal_counters, 0, sizeof(journal_counters));
	journal_last_commit_flush_count = 0;
}

void
mfs4_journal_note_lmfs_flush_ticks(uint64_t ticks)
{
	journal_counters.lmfs_flush_ticks += ticks;
}

void
mfs4_journal_note_device_flush_ticks(uint64_t ticks)
{
	journal_counters.device_flush_ticks += ticks;
}

void
mfs4_journal_note_write_chunk(size_t bytes)
{
	unsigned int bucket;

	if (bytes <= 32U * 1024U)
		bucket = 0;
	else if (bytes <= 64U * 1024U)
		bucket = 1;
	else if (bytes <= 128U * 1024U)
		bucket = 2;
	else if (bytes <= MFS4_WRITE_TX_CHUNK_MAX_BYTES)
		bucket = 3;
	else
		bucket = 4;
	journal_counters.write_chunk_count++;
	journal_counters.write_chunk_bytes += bytes;
	journal_counters.write_chunk_histogram[bucket]++;
	journal_counters.write_chunk_barrier_count +=
	    journal_last_commit_flush_count;
	journal_last_commit_flush_count = 0;
}

void
mfs4_journal_note_recovery_ticks(uint64_t ticks)
{
	journal_counters.recovery_ticks += ticks;
}

#if defined(MFS_SERVER) && (ENODATA > 0 || ENOENT > 0 || EINVAL > 0)
#error "MFS4 portable core compiled with userland (positive) errno inside the MFS server"
#endif

static int
mfs4_neg_err(int e)
{
	return e > 0 ? -e : e;
}

static uint32_t
crc32c_update(uint32_t crc, const uint8_t *data, size_t length)
{
	size_t i;
	unsigned int bit;

	for (i = 0; i < length; i++) {
		crc ^= data[i];
		for (bit = 0; bit < 8; bit++)
			crc = (crc >> 1) ^
			    ((crc & 1U) ? 0x82f63b78U : 0U);
	}
	return crc;
}

static uint32_t
crc32c_bytes(const void *data, size_t length)
{
	return crc32c_update(0xffffffffU, (const uint8_t *)data, length) ^
	    0xffffffffU;
}

static uint32_t
crc32c_block_with_zeroed_field(const uint8_t block[MFS4_BLOCK_SIZE],
    size_t field_offset)
{
	uint8_t copy[MFS4_BLOCK_SIZE];

	memcpy(copy, block, sizeof(copy));
	memset(copy + field_offset, 0, sizeof(uint32_t));
	return crc32c_bytes(copy, sizeof(copy));
}

static int
io_read_valid(const struct mfs4_journal_io *io)
{
	return io != NULL && io->read_block != NULL &&
	    io->geometry.total_blocks > MFS4_JOURNAL_COMMIT_BLOCK &&
	    io->geometry.total_blocks <= MFS4_MAX_BLOCKS &&
	    io->geometry.backup_block == io->geometry.total_blocks - 1 &&
	    io->geometry.data_start < io->geometry.backup_block;
}

static int
io_valid(const struct mfs4_journal_io *io)
{
	return io_read_valid(io) && io->write_block != NULL &&
	    io->flush != NULL;
}

/* Count successfully queued journal-block bytes, excluding home metadata. */
static int
journal_write_block(const struct mfs4_journal_io *io, uint64_t block,
    const void *data)
{
	int r;

	r = io->write_block(io->cookie, block, data);
	if (r == 0)
		journal_counters.journal_bytes_written += MFS4_BLOCK_SIZE;
	return r;
}

static int
home_block_valid(const struct mfs4_journal_io *io, uint64_t block,
    uint32_t type)
{
	const struct mfs4_journal_geometry *g = &io->geometry;

	if (block >= g->total_blocks || block == 0 || block == 1 ||
	    (block >= MFS4_JOURNAL_START &&
	    block <= MFS4_JOURNAL_COMMIT_BLOCK) ||
	    block == g->backup_block)
		return 0;

	switch (type) {
	case MFS4_JMETA_IMAP:
		return block >= g->imap_start &&
		    block - g->imap_start < g->imap_blocks;
	case MFS4_JMETA_ZMAP:
		return block >= g->zmap_start &&
		    block - g->zmap_start < g->zmap_blocks;
	case MFS4_JMETA_INODE:
		return block >= g->inode_table_start &&
		    block - g->inode_table_start < g->inode_table_blocks;
	case MFS4_JMETA_STATE:
		return block == g->state_block;
	case MFS4_JMETA_INDIRECT:
	case MFS4_JMETA_DIRECTORY:
	case MFS4_JMETA_XATTR:
		return block >= g->data_start &&
		    block < g->backup_block;
	default:
		return 0;
	}
}

static int
read_commit(const struct mfs4_journal_io *io,
    uint8_t commit[MFS4_BLOCK_SIZE], int *valid)
{
	int r;

	journal_counters.commit_record_read_count++;
	r = io->read_block(io->cookie, MFS4_JOURNAL_COMMIT_BLOCK, commit);
	if (r != 0)
		return r;

	*valid = 0;
	if (memcmp(commit, MFS4_JOURNAL_COMMIT_MAGIC, 8) != 0)
		return 0;
	if (mfs4_get_le32(commit + MFS4_JC_MARKER) !=
	    MFS4_JOURNAL_COMMIT_MARKER)
		return 0;
	if (mfs4_get_le32(commit + MFS4_JC_CRC) !=
	    crc32c_block_with_zeroed_field(commit, MFS4_JC_CRC))
		return 0;
	*valid = 1;
	return 0;
}

static int
validate_header(const struct mfs4_journal_io *io,
    const uint8_t header[MFS4_BLOCK_SIZE],
    const uint8_t commit[MFS4_BLOCK_SIZE], uint32_t *count_out)
{
	uint32_t count, i, desc_bytes, crc;
	uint64_t home;

	if (memcmp(header, MFS4_JOURNAL_HEADER_MAGIC, 8) != 0 ||
	    mfs4_get_le32(header + MFS4_JH_VERSION) !=
	    MFS4_JOURNAL_VERSION)
		return EIO;

	count = mfs4_get_le32(header + MFS4_JH_COUNT);
	desc_bytes = mfs4_get_le32(header + MFS4_JH_DESC_BYTES);
	if (count == 0 || count > MFS4_JOURNAL_MAX_IMAGES ||
	    desc_bytes != count * MFS4_JDESC_SIZE ||
	    mfs4_get_le32(header + MFS4_JH_FLAGS) != 0 ||
	    mfs4_get_le64(header + MFS4_JH_VOLUME_GEN) !=
	    io->geometry.volume_generation ||
	    mfs4_get_le64(header + MFS4_JH_SEQUENCE) !=
	    mfs4_get_le64(commit + MFS4_JC_SEQUENCE) ||
	    count != mfs4_get_le32(commit + MFS4_JC_COUNT) ||
	    mfs4_get_le32(header + MFS4_JH_CRC) !=
	    mfs4_get_le32(commit + MFS4_JC_HEADER_CRC) ||
	    mfs4_get_le32(header + MFS4_JH_CRC) !=
	    crc32c_block_with_zeroed_field(header, MFS4_JH_CRC))
		return EIO;

	crc = MFS4_JH_DESCRIPTORS + desc_bytes;
	for (i = crc; i < MFS4_JH_CRC; i++) {
		if (header[i] != 0)
			return EIO;
	}

	for (i = 0; i < count; i++) {
		const uint8_t *desc = header + MFS4_JH_DESCRIPTORS +
		    i * MFS4_JDESC_SIZE;
		uint32_t type = mfs4_get_le32(desc + 12);
		uint32_t j;

		home = mfs4_get_le64(desc);
		if (!home_block_valid(io, home, type))
			return EIO;
		for (j = 0; j < i; j++) {
			const uint8_t *prior = header + MFS4_JH_DESCRIPTORS +
			    j * MFS4_JDESC_SIZE;
			if (mfs4_get_le64(prior) == home)
				return EIO;
		}
	}

	for (i = MFS4_JC_RESERVED; i < MFS4_JC_CRC; i++) {
		if (commit[i] != 0)
			return EIO;
	}
	*count_out = count;
	return 0;
}

int
mfs4_journal_pending(const struct mfs4_journal_io *io)
{
	uint8_t commit[MFS4_BLOCK_SIZE];
	int valid, r;

	if (!io_valid(io))
		return mfs4_neg_err(EINVAL);
	r = read_commit(io, commit, &valid);
	if (r != 0)
		return -(r < 0 ? -r : EIO);
	return valid;
}

int
mfs4_journal_validate(const struct mfs4_journal_io *io)
{
	uint8_t header[MFS4_BLOCK_SIZE], commit[MFS4_BLOCK_SIZE];
	uint8_t image[MFS4_BLOCK_SIZE];
	uint32_t count, i, crc_state, expected_crc;
	int valid, r;

	if (!io_read_valid(io))
		return mfs4_neg_err(EINVAL);
	if ((r = read_commit(io, commit, &valid)) != 0)
		return -(r < 0 ? -r : EIO);
	if (!valid)
		return 0;
	if ((r = io->read_block(io->cookie, MFS4_JOURNAL_HEADER_BLOCK,
	    header)) != 0)
		return -(r < 0 ? -r : EIO);
	if ((r = validate_header(io, header, commit, &count)) != 0)
		return -r;

	crc_state = 0xffffffffU;
	for (i = 0; i < count; i++) {
		const uint8_t *desc = header + MFS4_JH_DESCRIPTORS +
		    i * MFS4_JDESC_SIZE;
		if ((r = io->read_block(io->cookie,
		    MFS4_JOURNAL_IMAGES_START + i, image)) != 0)
			return -(r < 0 ? -r : EIO);
		expected_crc = mfs4_get_le32(desc + 8);
		if (crc32c_bytes(image, sizeof(image)) != expected_crc)
			return -EIO;
		crc_state = crc32c_update(crc_state, image, sizeof(image));
	}
	crc_state ^= 0xffffffffU;
	if (crc_state != mfs4_get_le32(commit + MFS4_JC_IMAGES_CRC))
		return -EIO;
	return 1;
}

static int
mfs4_journal_tx_begin_init(struct mfs4_journal_tx *tx,
    const struct mfs4_journal_io *io, uint64_t sequence,
    enum mfs4_journal_runtime_state *runtime_state)
{
	if (tx == NULL || !io_valid(io))
		return EINVAL;
	tx->io = io;
	tx->runtime_state = runtime_state;
	tx->sequence = sequence;
	tx->count = 0;
	tx->active = 1;
	return 0;
}

int
mfs4_journal_tx_begin(struct mfs4_journal_tx *tx,
    const struct mfs4_journal_io *io, uint64_t sequence)
{
	int pending;

	journal_counters.tx_begin_count++;
	if (tx == NULL || !io_valid(io))
		return EINVAL;
	pending = mfs4_journal_pending(io);
	if (pending < 0)
		return -pending;
	if (pending)
		return EBUSY;
	return mfs4_journal_tx_begin_init(tx, io, sequence, NULL);
}

int
mfs4_journal_tx_begin_cached(struct mfs4_journal_tx *tx,
    const struct mfs4_journal_io *io, uint64_t sequence,
    enum mfs4_journal_runtime_state *runtime_state)
{
	journal_counters.tx_begin_count++;
	journal_counters.tx_begin_cached_count++;
	if (runtime_state == NULL)
		return EINVAL;
	switch (*runtime_state) {
	case MFS4_JSTATE_EMPTY:
		break;
	case MFS4_JSTATE_UNKNOWN:
		return EIO;
	case MFS4_JSTATE_COMMITTED:
		return EBUSY;
	case MFS4_JSTATE_FAILED_RO:
		return EROFS;
	default:
		return EINVAL;
	}
	return mfs4_journal_tx_begin_init(tx, io, sequence, runtime_state);
}

int
mfs4_journal_mount_scan(const struct mfs4_journal_io *io,
    enum mfs4_journal_runtime_state *runtime_state)
{
	int r;

	if (runtime_state == NULL)
		return EINVAL;
	*runtime_state = MFS4_JSTATE_UNKNOWN;
	r = mfs4_journal_validate(io);
	if (r < 0) {
		*runtime_state = MFS4_JSTATE_FAILED_RO;
		return -r;
	}
	*runtime_state = r == 0 ? MFS4_JSTATE_EMPTY :
	    MFS4_JSTATE_COMMITTED;
	return 0;
}

int
mfs4_journal_mount_replay(const struct mfs4_journal_io *io,
    enum mfs4_journal_runtime_state *runtime_state)
{
	int r;

	if (runtime_state == NULL ||
	    *runtime_state != MFS4_JSTATE_COMMITTED)
		return EINVAL;
	r = mfs4_journal_replay(io);
	if (r != 0) {
		*runtime_state = MFS4_JSTATE_FAILED_RO;
		return r;
	}
	/* Replay includes the durable home flush and Commit Record clear flush. */
	*runtime_state = MFS4_JSTATE_EMPTY;
	return 0;
}

int
mfs4_journal_tx_find_meta(struct mfs4_journal_tx *tx,
    uint64_t home_block, const uint8_t **image_out)
{
	uint32_t i;

	if (tx == NULL || image_out == NULL)
		return EINVAL;
	if (!tx->active)
		return ENOENT;
	for (i = 0; i < tx->count; i++) {
		if (tx->images[i].home_block == home_block) {
			*image_out = tx->images[i].data;
			return 0;
		}
	}
	return ENOENT;
}

int
mfs4_journal_tx_get_meta(struct mfs4_journal_tx *tx,
    uint64_t home_block, uint32_t metadata_type, uint8_t **image_out)
{
	uint32_t i;
	int r;
	struct mfs4_journal_image *image;

	if (tx == NULL || !tx->active || image_out == NULL)
		return EINVAL;
	if (!home_block_valid(tx->io, home_block, metadata_type))
		return EINVAL;

	for (i = 0; i < tx->count; i++) {
		if (tx->images[i].home_block == home_block) {
			if (tx->images[i].metadata_type != metadata_type)
				return EINVAL;
			*image_out = tx->images[i].data;
			return 0;
		}
	}
	if (tx->count == MFS4_JOURNAL_MAX_IMAGES)
		return E2BIG;

	image = &tx->images[tx->count];
	memset(image, 0, sizeof(*image));
	r = tx->io->read_block(tx->io->cookie, home_block, image->data);
	if (r != 0)
		return r;
	image->home_block = home_block;
	image->metadata_type = metadata_type;
	tx->count++;
	*image_out = image->data;
	return 0;
}

static void
mfs4_journal_tx_finish(struct mfs4_journal_tx *tx)
{
	tx->active = 0;
	tx->count = 0;
	tx->io = NULL;
	tx->runtime_state = NULL;
	tx->sequence = 0;
}

void
mfs4_journal_tx_abort(struct mfs4_journal_tx *tx)
{
	if (tx == NULL)
		return;
	if (tx->active)
		journal_counters.tx_abort_count++;
	/* Never turn a transaction back to EMPTY after its commit point. */
	if (tx->runtime_state != NULL &&
	    *tx->runtime_state == MFS4_JSTATE_COMMITTED)
		*tx->runtime_state = MFS4_JSTATE_FAILED_RO;
	mfs4_journal_tx_finish(tx);
}

int
mfs4_journal_tx_commit(struct mfs4_journal_tx *tx)
{
	uint8_t block[MFS4_BLOCK_SIZE];
	uint32_t i, images_crc;
	int err, commit_attempted = 0;
	const struct mfs4_journal_io *io;
	enum mfs4_journal_runtime_state *runtime_state;

	if (tx == NULL || !tx->active || !io_valid(tx->io))
		return EINVAL;
	io = tx->io;
	runtime_state = tx->runtime_state;
	journal_counters.tx_commit_count++;
	journal_counters.image_count_histogram[tx->count]++;
	journal_last_commit_flush_count = 0;
	if (tx->count == 0) {
		journal_counters.tx_commit_success_count++;
		mfs4_journal_tx_finish(tx);
		return 0;
	}

	/*
	 * Stage the journal Header/Images before B1. The I/O adapter's flush
	 * contract must drain both prior ordered data writes and these journal
	 * writes for this volume before flushing the device's volatile cache.
	 * Do not issue the Commit Record until this combined barrier succeeds.
	 * Callers must not dirty home metadata buffers during a tx.
	 */
	memset(block, 0, sizeof(block));
	memcpy(block, MFS4_JOURNAL_HEADER_MAGIC, 8);
	mfs4_put_le32(block + MFS4_JH_VERSION, MFS4_JOURNAL_VERSION);
	mfs4_put_le32(block + MFS4_JH_COUNT, tx->count);
	mfs4_put_le64(block + MFS4_JH_SEQUENCE, tx->sequence);
	mfs4_put_le64(block + MFS4_JH_VOLUME_GEN,
	    io->geometry.volume_generation);
	mfs4_put_le32(block + MFS4_JH_DESC_BYTES,
	    tx->count * MFS4_JDESC_SIZE);

	images_crc = 0xffffffffU;
	for (i = 0; i < tx->count; i++) {
		uint8_t *desc = block + MFS4_JH_DESCRIPTORS +
		    i * MFS4_JDESC_SIZE;
		struct mfs4_journal_image *image = &tx->images[i];

		mfs4_put_le64(desc, image->home_block);
		mfs4_put_le32(desc + 8, crc32c_bytes(image->data,
		    MFS4_BLOCK_SIZE));
		mfs4_put_le32(desc + 12, image->metadata_type);
		images_crc = crc32c_update(images_crc, image->data,
		    MFS4_BLOCK_SIZE);
	}
	images_crc ^= 0xffffffffU;
	mfs4_put_le32(block + MFS4_JH_CRC,
	    crc32c_block_with_zeroed_field(block, MFS4_JH_CRC));

	if ((err = journal_write_block(io, MFS4_JOURNAL_HEADER_BLOCK,
	    block)) != 0)
		goto precommit_fail;
	for (i = 0; i < tx->count; i++) {
		if ((err = journal_write_block(io,
		    MFS4_JOURNAL_IMAGES_START + i,
		    tx->images[i].data)) != 0)
			goto precommit_fail;
	}
	journal_counters.barrier_flush_count[0]++;
	journal_last_commit_flush_count++;
	if ((err = io->flush(io->cookie)) != 0)
		goto precommit_fail;

	memset(block, 0, sizeof(block));
	memcpy(block, MFS4_JOURNAL_COMMIT_MAGIC, 8);
	mfs4_put_le64(block + MFS4_JC_SEQUENCE, tx->sequence);
	mfs4_put_le32(block + MFS4_JC_COUNT, tx->count);
	/* Header CRC is copied from the just-built header block. */
	{
		uint8_t header[MFS4_BLOCK_SIZE];
		if ((err = io->read_block(io->cookie,
		    MFS4_JOURNAL_HEADER_BLOCK, header)) != 0)
			goto precommit_fail;
		mfs4_put_le32(block + MFS4_JC_HEADER_CRC,
		    mfs4_get_le32(header + MFS4_JH_CRC));
	}
	mfs4_put_le32(block + MFS4_JC_IMAGES_CRC, images_crc);
	mfs4_put_le32(block + MFS4_JC_MARKER, MFS4_JOURNAL_COMMIT_MARKER);
	mfs4_put_le32(block + MFS4_JC_CRC,
	    crc32c_block_with_zeroed_field(block, MFS4_JC_CRC));

	commit_attempted = 1;
	if ((err = journal_write_block(io,
	    MFS4_JOURNAL_COMMIT_BLOCK, block)) != 0)
		goto uncertain_fail;
	journal_counters.barrier_flush_count[1]++;
	journal_last_commit_flush_count++;
	if ((err = io->flush(io->cookie)) != 0)
		goto uncertain_fail;

	/* B2 is durable: remember that replay is now mandatory. */
	if (runtime_state != NULL)
		*runtime_state = MFS4_JSTATE_COMMITTED;

	/* Commit point reached. Redo images may now be applied to home blocks. */
	for (i = 0; i < tx->count; i++) {
		if ((err = io->write_block(io->cookie,
		    tx->images[i].home_block, tx->images[i].data)) != 0)
			goto uncertain_fail;
	}
	journal_counters.barrier_flush_count[2]++;
	journal_last_commit_flush_count++;
	if ((err = io->flush(io->cookie)) != 0)
		goto uncertain_fail;

	memset(block, 0, sizeof(block));
	if ((err = journal_write_block(io,
	    MFS4_JOURNAL_COMMIT_BLOCK, block)) != 0)
		goto uncertain_fail;
	journal_counters.barrier_flush_count[3]++;
	journal_last_commit_flush_count++;
	if ((err = io->flush(io->cookie)) != 0)
		goto uncertain_fail;

	/* B4 is durable; only now may the cached state become EMPTY. */
	if (runtime_state != NULL)
		*runtime_state = MFS4_JSTATE_EMPTY;
	journal_counters.tx_commit_success_count++;
	journal_counters.tx_commit_barrier_success_count++;
	mfs4_journal_tx_finish(tx);
	return 0;

precommit_fail:
	journal_counters.tx_abort_count++;
	mfs4_journal_tx_finish(tx);
	return err < 0 ? err : EIO;

uncertain_fail:
	(void)commit_attempted;
	journal_counters.tx_abort_count++;
	if (runtime_state != NULL)
		*runtime_state = MFS4_JSTATE_FAILED_RO;
	if (io->fail_closed != NULL)
		io->fail_closed(io->cookie);
	mfs4_journal_tx_finish(tx);
	return err < 0 ? err : EIO;
}

int
mfs4_journal_replay(const struct mfs4_journal_io *io)
{
	uint8_t header[MFS4_BLOCK_SIZE], commit[MFS4_BLOCK_SIZE];
	uint8_t image[MFS4_BLOCK_SIZE], zero[MFS4_BLOCK_SIZE];
	uint32_t count, i, crc_state, expected_crc, desc_crc;
	int valid, r;

	if (!io_valid(io))
		return EINVAL;
	if ((r = read_commit(io, commit, &valid)) != 0)
		return r;
	if (!valid)
		return 0;

	if ((r = io->read_block(io->cookie, MFS4_JOURNAL_HEADER_BLOCK,
	    header)) != 0)
		return r < 0 ? r : EIO;
	if ((r = validate_header(io, header, commit, &count)) != 0)
		return r;

	crc_state = 0xffffffffU;
	for (i = 0; i < count; i++) {
		const uint8_t *desc = header + MFS4_JH_DESCRIPTORS +
		    i * MFS4_JDESC_SIZE;
		expected_crc = mfs4_get_le32(desc + 8);
		if ((r = io->read_block(io->cookie,
		    MFS4_JOURNAL_IMAGES_START + i, image)) != 0)
			return r < 0 ? r : EIO;
		desc_crc = crc32c_bytes(image, sizeof(image));
		if (desc_crc != expected_crc)
			return EIO;
		crc_state = crc32c_update(crc_state, image, sizeof(image));
	}
	crc_state ^= 0xffffffffU;
	if (crc_state != mfs4_get_le32(commit + MFS4_JC_IMAGES_CRC))
		return EIO;

	/* Do not modify home metadata until every descriptor and image is valid. */
	for (i = 0; i < count; i++) {
		const uint8_t *desc = header + MFS4_JH_DESCRIPTORS +
		    i * MFS4_JDESC_SIZE;
		if ((r = io->read_block(io->cookie,
		    MFS4_JOURNAL_IMAGES_START + i, image)) != 0)
			goto replay_fail;
		if ((r = io->write_block(io->cookie,
		    mfs4_get_le64(desc), image)) != 0)
			goto replay_fail;
	}
	if ((r = io->flush(io->cookie)) != 0)
		goto replay_fail;

	memset(zero, 0, sizeof(zero));
	if ((r = journal_write_block(io,
	    MFS4_JOURNAL_COMMIT_BLOCK, zero)) != 0)
		goto replay_fail;
	if ((r = io->flush(io->cookie)) != 0)
		goto replay_fail;
	return 0;

replay_fail:
	if (io->fail_closed != NULL)
		io->fail_closed(io->cookie);
	return r < 0 ? r : EIO;
}
