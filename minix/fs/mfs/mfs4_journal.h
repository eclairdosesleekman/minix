/* MFS4 fixed redo journal: transaction API and byte-level journal contract. */
#ifndef _MFS4_JOURNAL_H
#define _MFS4_JOURNAL_H

#include <stddef.h>
#include <stdint.h>
#include <minix/mfs4_disk.h>

#define MFS4_JOURNAL_VERSION       1U
#define MFS4_JOURNAL_HEADER_MAGIC  "MFS4JHDR"
#define MFS4_JOURNAL_COMMIT_MAGIC  "MFS4JCMT"
#define MFS4_JOURNAL_COMMIT_MARKER 0x4d465334U

enum mfs4_journal_runtime_state {
	MFS4_JSTATE_UNKNOWN,
	MFS4_JSTATE_EMPTY,
	MFS4_JSTATE_COMMITTED,
	MFS4_JSTATE_FAILED_RO
};

/*
 * Volatile diagnostics for Phase 3 cache verification and Phase 5
 * performance acceptance. Image histogram buckets are exact unique-image
 * counts (0..64); write chunk buckets are <=32/64/128/256 KiB and >256 KiB.
 * Flush times are MINIX clock ticks and must be interpreted using sys_hz().
 */
#define MFS4_WRITE_CHUNK_HISTOGRAM_BUCKETS 5U

struct mfs4_journal_counters {
	uint64_t tx_begin_count;
	uint64_t tx_begin_cached_count;
	uint64_t commit_record_read_count;
	uint64_t tx_commit_count;
	uint64_t tx_commit_success_count;
	uint64_t tx_commit_barrier_success_count;
	uint64_t tx_abort_count;
	uint64_t write_chunk_barrier_count;
	uint64_t image_count_histogram[MFS4_JOURNAL_MAX_IMAGES + 1U];
	uint64_t barrier_flush_count[4];
	uint64_t lmfs_flush_ticks;
	uint64_t device_flush_ticks;
	uint64_t journal_bytes_written;
	uint64_t write_chunk_count;
	uint64_t write_chunk_bytes;
	uint64_t write_chunk_histogram[MFS4_WRITE_CHUNK_HISTOGRAM_BUCKETS];
	uint64_t recovery_ticks;
};

/* MFS4 4.1 Phase 2 write transaction limits (software-only; disk format v1). */
#define MFS4_WRITE_TX_CHUNK_MAX_BYTES (256U * 1024U)
#define MFS4_TX_SOFT_IMAGE_LIMIT       48U
/*
 * A single 4 KiB write step can add at most: one data zone and three
 * indirect zones, each with a bitmap image, three indirect images, and
 * the inode-table image (8 unique images total). Keep this below the hard
 * 64-image journal limit even when the soft threshold is crossed mid-step.
 */
#define MFS4_TX_MAX_WRITE_BLOCK_IMAGES 8U
#if (MFS4_TX_SOFT_IMAGE_LIMIT + MFS4_TX_MAX_WRITE_BLOCK_IMAGES) > MFS4_JOURNAL_MAX_IMAGES
#error "MFS4 write soft budget leaves insufficient room for one block step"
#endif

static inline size_t
mfs4_write_tx_chunk_size(size_t remaining)
{
	return remaining > MFS4_WRITE_TX_CHUNK_MAX_BYTES ?
	    MFS4_WRITE_TX_CHUNK_MAX_BYTES : remaining;
}

static inline int
mfs4_tx_image_budget_reached(unsigned int image_count)
{
	return image_count >= MFS4_TX_SOFT_IMAGE_LIMIT;
}

#define MFS4_JMETA_IMAP      1U
#define MFS4_JMETA_ZMAP      2U
#define MFS4_JMETA_INODE     3U
#define MFS4_JMETA_INDIRECT  4U
#define MFS4_JMETA_DIRECTORY 5U
#define MFS4_JMETA_XATTR     6U
#define MFS4_JMETA_STATE     7U

#define MFS4_JH_VERSION       8U
#define MFS4_JH_COUNT         12U
#define MFS4_JH_SEQUENCE      16U
#define MFS4_JH_VOLUME_GEN    24U
#define MFS4_JH_DESC_BYTES    32U
#define MFS4_JH_FLAGS         36U
#define MFS4_JH_DESCRIPTORS   40U
#define MFS4_JH_CRC           4092U
#define MFS4_JDESC_SIZE       16U

#define MFS4_JC_SEQUENCE      8U
#define MFS4_JC_COUNT         16U
#define MFS4_JC_HEADER_CRC    20U
#define MFS4_JC_IMAGES_CRC    24U
#define MFS4_JC_MARKER         28U
#define MFS4_JC_RESERVED       32U
#define MFS4_JC_CRC            4092U

struct mfs4_journal_geometry {
	uint64_t total_blocks;
	uint64_t imap_start;
	uint64_t zmap_start;
	uint64_t inode_table_start;
	uint64_t state_block;
	uint64_t data_start;
	uint64_t backup_block;
	uint64_t volume_generation;
	uint32_t imap_blocks;
	uint32_t zmap_blocks;
	uint64_t inode_table_blocks;
};

struct mfs4_journal_io {
	void *cookie;
	struct mfs4_journal_geometry geometry;
	int (*read_block)(void *cookie, uint64_t block, void *data);
	int (*write_block)(void *cookie, uint64_t block, const void *data);
	/*
	 * Drain all ordered data and journal writes for this device, then flush
	 * its volatile write cache. This is the combined pre-commit B1 barrier.
	 */
	int (*flush)(void *cookie);
	void (*fail_closed)(void *cookie);
};

struct mfs4_journal_image {
	uint64_t home_block;
	uint32_t metadata_type;
	uint32_t reserved;
	uint8_t data[MFS4_BLOCK_SIZE];
};

/*
 * Allocate this object statically or from a mount-time pool. It is about
 * 256 KiB and deliberately contains all 64 image buffers up front.
 */
struct mfs4_journal_tx {
	const struct mfs4_journal_io *io;
	enum mfs4_journal_runtime_state *runtime_state;
	uint64_t sequence;
	uint32_t count;
	int active;
	struct mfs4_journal_image images[MFS4_JOURNAL_MAX_IMAGES];
};

int mfs4_journal_tx_begin(struct mfs4_journal_tx *tx,
    const struct mfs4_journal_io *io, uint64_t sequence);
/* Begin without a Commit Record read; caller must hold a mount-validated EMPTY state. */
int mfs4_journal_tx_begin_cached(struct mfs4_journal_tx *tx,
    const struct mfs4_journal_io *io, uint64_t sequence,
    enum mfs4_journal_runtime_state *runtime_state);
/* Mount always starts at UNKNOWN and scans/validates the on-disk journal. */
int mfs4_journal_mount_scan(const struct mfs4_journal_io *io,
    enum mfs4_journal_runtime_state *runtime_state);
int mfs4_journal_mount_replay(const struct mfs4_journal_io *io,
    enum mfs4_journal_runtime_state *runtime_state);
void mfs4_journal_get_counters(struct mfs4_journal_counters *out);
void mfs4_journal_reset_counters(void);
void mfs4_journal_note_lmfs_flush_ticks(uint64_t ticks);
void mfs4_journal_note_device_flush_ticks(uint64_t ticks);
void mfs4_journal_note_write_chunk(size_t bytes);
void mfs4_journal_note_recovery_ticks(uint64_t ticks);
int mfs4_journal_tx_get_meta(struct mfs4_journal_tx *tx,
    uint64_t home_block, uint32_t metadata_type, uint8_t **image_out);
int mfs4_journal_tx_find_meta(struct mfs4_journal_tx *tx,
    uint64_t home_block, const uint8_t **image_out);
int mfs4_journal_tx_commit(struct mfs4_journal_tx *tx);
void mfs4_journal_tx_abort(struct mfs4_journal_tx *tx);

/* Current in-memory unique-image count for the active mounted-volume tx. */
unsigned int mfs4_tx_image_count(void);

/* Replay is idempotent. A valid commit record is never discarded on error. */
int mfs4_journal_replay(const struct mfs4_journal_io *io);
/* Return 1 for a valid committed transaction, 0 for no valid commit, <0 error. */
int mfs4_journal_pending(const struct mfs4_journal_io *io);
/* Like pending(), but validates the header and every image without writing. */
int mfs4_journal_validate(const struct mfs4_journal_io *io);

#endif /* _MFS4_JOURNAL_H */
