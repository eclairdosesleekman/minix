CC?=cc
CFLAGS?=-O2
CFLAGS+=-std=c99 -Wall -Wextra -Werror -I../../include -I../../fs/mfs

TESTS=mfs4_journal_test mfs4_orphan_test mfs4_xattr_test mfs4_acl_test mfs4_fsck_test
GUEST_TESTS=mfs4_phase4_fs_test
PHASE5_TESTS=mfs4_fs_bench mfs4_install_tree_stats
JOURNAL_CORE=../../fs/mfs/mfs4_journal_core.c
ORPHAN_CORE=../../fs/mfs/mfs4_orphan_core.c
XATTR_CORE=../../fs/mfs/mfs4_xattr_core.c

all: ${TESTS} ${GUEST_TESTS} ${PHASE5_TESTS}

mfs4_journal_test: mfs4_journal_test.c ${JOURNAL_CORE} ../../fs/mfs/mfs4_journal.h
	${CC} ${CFLAGS} -o $@ mfs4_journal_test.c ${JOURNAL_CORE}

mfs4_orphan_test: mfs4_orphan_test.c ${ORPHAN_CORE} ../../fs/mfs/mfs4_orphan_core.h ../../include/minix/mfs4_disk.h
	${CC} ${CFLAGS} -o $@ mfs4_orphan_test.c ${ORPHAN_CORE}

mfs4_xattr_test: mfs4_xattr_test.c ${XATTR_CORE} ../../fs/mfs/mfs4_xattr_core.h ../../include/minix/mfs4_disk.h
	${CC} ${CFLAGS} -o $@ mfs4_xattr_test.c ${XATTR_CORE}

mfs4_acl_test: mfs4_acl_test.c ../../include/minix/posix_acl.h
	${CC} ${CFLAGS} -o $@ mfs4_acl_test.c

mfs4_fsck_test: mfs4_fsck_test.c ../../fs/mfs/mfs4_fsck_core.c ../../fs/mfs/mfs4_journal_core.c ../../fs/mfs/mfs4_orphan_core.c ../../fs/mfs/mfs4_xattr_core.c
	${CC} ${CFLAGS} -o $@ mfs4_fsck_test.c ../../fs/mfs/mfs4_fsck_core.c ../../fs/mfs/mfs4_journal_core.c ../../fs/mfs/mfs4_orphan_core.c ../../fs/mfs/mfs4_xattr_core.c

mfs4_fs_bench: mfs4_fs_bench.c
	${CC} ${CFLAGS} -o $@ mfs4_fs_bench.c

mfs4_install_tree_stats: mfs4_install_tree_stats.c
	${CC} ${CFLAGS} -o $@ mfs4_install_tree_stats.c

# Built by host CI; run this executable inside MINIX on mounted test volumes.
mfs4_phase4_fs_test: mfs4_phase4_fs_test.c
	${CC} ${CFLAGS} -o $@ mfs4_phase4_fs_test.c

test: ${TESTS} ${GUEST_TESTS} ${PHASE5_TESTS}
	./mfs4_journal_test
	./mfs4_orphan_test
	./mfs4_xattr_test
	./mfs4_acl_test
	./mfs4_fsck_test
	sh -n mfs4_perf_matrix.sh
	python3 -m py_compile mfs4_perf_compare.py check_phase5_instrumentation.py
	python3 check_phase5_instrumentation.py
	@tmp=$(mktemp -d); \
		./mfs4_fs_bench "$tmp" HOST_SMOKE 2 1 warm 1 all > "$tmp/all.csv" && \
		grep -q 'many_small_files' "$tmp/all.csv" && \
		grep -q 'chunk_write_256k' "$tmp/all.csv" && \
		./mfs4_fs_bench "$tmp" HOST_SMOKE 1 1 warm 2 1m_write > "$tmp/one-mib.csv" && \
		grep -q 'sequential_write_1m' "$tmp/one-mib.csv" && \
		./mfs4_install_tree_stats "$tmp" HOST_SMOKE > "$tmp/tree.csv" && \
		grep -q 'HOST_SMOKE' "$tmp/tree.csv"; result=$?; rm -rf "$tmp"; exit $result

clean:
	rm -f ${TESTS} ${GUEST_TESTS} ${PHASE5_TESTS}

.PHONY: all test clean
