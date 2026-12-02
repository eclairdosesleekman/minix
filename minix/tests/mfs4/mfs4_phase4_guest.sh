#!/bin/sh
#
# Run inside MINIX/amd64 after mounting one MFS3 golden volume and one MFS4
# volume read-write.  This script never formats, mounts, or unmounts devices.
#
set -eu

fail()
{
	printf '%s\n' "FAIL: $*" >&2
	exit 1
}

[ "$#" -eq 2 ] || fail "usage: $0 <mfs3-mountpoint> <mfs4-mountpoint>"
MFS3_MOUNT=$1
MFS4_MOUNT=$2

[ -d "$MFS3_MOUNT" ] || fail "MFS3 mountpoint is not a directory: $MFS3_MOUNT"
[ -d "$MFS4_MOUNT" ] || fail "MFS4 mountpoint is not a directory: $MFS4_MOUNT"
[ "$MFS3_MOUNT" != "$MFS4_MOUNT" ] || fail "use two distinct mountpoints"

work=
cleanup()
{
	if [ -n "$work" ]; then
		rm -rf "$work"
	fi
}
trap cleanup 0 HUP INT TERM

run_vfs_suite()
{
	label=$1
	mountpoint=$2
	work="$mountpoint/.mfs4-phase4-$label-$$"

	printf '%s\n' "Testing $label at $mountpoint"
	mkdir "$work" || fail "cannot create test directory on $label"

	mkdir "$work/dir"
	printf '%s\n' "phase4-vfs-$label" > "$work/dir/data"
	[ "$(cat "$work/dir/data")" = "phase4-vfs-$label" ] ||
		fail "$label create/read"
	mv "$work/dir/data" "$work/dir/renamed"
	ln "$work/dir/renamed" "$work/dir/hardlink"
	[ "$(cat "$work/dir/hardlink")" = "phase4-vfs-$label" ] ||
		fail "$label hard link"
	ln -s renamed "$work/dir/symlink"
	[ "$(cat "$work/dir/symlink")" = "phase4-vfs-$label" ] ||
		fail "$label symbolic link"
	touch "$work/dir/renamed"

	# Truncate an existing file to zero bytes.
	dd if=/dev/zero of="$work/truncate" bs=4096 count=4 2>/dev/null
	: > "$work/truncate"
	bytes=$(wc -c < "$work/truncate" | tr -d ' ')
	[ "$bytes" -eq 0 ] || fail "$label truncate"

	# Exercise the 256 KiB boundary and an unaligned one-byte overwrite.
	dd if=/dev/zero of="$work/boundary" bs=4096 count=64 2>/dev/null
	printf 'Z' | dd of="$work/boundary" bs=1 seek=262143 conv=notrunc 2>/dev/null
	bytes=$(wc -c < "$work/boundary" | tr -d ' ')
	[ "$bytes" -eq 262144 ] || fail "$label 256 KiB/unaligned write"

	# Sparse extension past a hole.
	dd if=/dev/zero of="$work/sparse" bs=4096 count=1 seek=16 2>/dev/null
	bytes=$(wc -c < "$work/sparse" | tr -d ' ')
	[ "$bytes" -eq 69632 ] || fail "$label sparse extension"

	# Directory create, rename, and removal.
	mkdir -p "$work/tree/child"
	mv "$work/tree" "$work/tree-renamed"
	rmdir "$work/tree-renamed/child"
	rmdir "$work/tree-renamed"

	# Verify an open file remains readable after unlink.
	printf '%s\n' "open-unlink-$label" > "$work/open-unlink"
	(
		exec 3< "$work/open-unlink"
		rm "$work/open-unlink"
		[ "$(cat <&3)" = "open-unlink-$label" ]
	) || fail "$label open-unlink"

	# Repeated small namespace transactions exercise create/unlink paths.
	i=0
	while [ "$i" -lt 24 ]; do
		printf '%s\n' "$i" > "$work/many-$i"
		i=$((i + 1))
	done
	rm -f "$work"/many-*

	sync
	rm -rf "$work"
	work=
	printf '%s\n' "PASS: $label VFS smoke tests"
}

run_vfs_suite MFS3 "$MFS3_MOUNT"
run_vfs_suite MFS4 "$MFS4_MOUNT"
printf '%s\n' "MFS3/MFS4 Phase 4 VFS smoke tests passed"
