/*
* Copyright (c) 2026 The FreeBSD Foundation
*
* SPDX-License-Identifier: BSD-2-Clause
*
* This software was developed by Benjamin Stürz <benni@stuerz.xyz>
* under sponsorship from the FreeBSD Foundation.
*/

#include <err.h>
#include <inttypes.h>
#include <sys/errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "fsck_ext2fs.h"

int
main(int argc, char *argv[])
{
	int ch, ret = 0;

	/* Interleave reports, prompts, and fixes in order. */
	setvbuf(stdout, NULL, _IONBF, 0);

	while ((ch = getopt(argc, argv, "b:Cdfnpy")) != -1) {
		switch (ch) {
		case 'b':
			skipclean = 0;
			bflag = atoi(optarg);
			printf("Alternate super block location: %d\n", bflag);
			break;
		case 'C':
			ckclean++;
			break;
		case 'd':
			debug++;
			break;
		case 'f':
			skipclean = 0;
			break;
		case 'n':
			nflag++;
			yflag = 0;
			break;
		case 'p':
			preen++;
			ckclean++;
			break;
		case 'y':
			yflag++;
			nflag = 0;
			break;
		default:
			usage();
		}
	}
	argc -= optind;
	argv += optind;
	if (argc < 1)
		usage();

	while (argc-- > 0)
		ret |= checkfilesys(*argv++);
	return (ret);
}

/*
 * Replay the journal when the filesystem says it needs recovery.
 * Without a replay the passes would check the pre-journal state of
 * everything the log still holds; an unparsable journal can be reset
 * (losing the log) like e2fsck does.  Read-only runs only report.
 */
void
journal_check(void)
{
	struct ext2fs_journal_info info;
	struct inodesc idesc;
	struct ext2fs *fs = &disk.d_fs;

	if ((le32toh(fs->e2fs_features_incompat) &
	    EXT2F_INCOMPAT_RECOVER) == 0)
		return;
	if ((le32toh(fs->e2fs_features_compat) & EXT2F_COMPAT_HASJOURNAL)
	    == 0) {
		/* A stale flag with no journal behind it. */
		pwarn("NEEDS RECOVERY FLAG SET WITHOUT JOURNAL\n");
		memset(&idesc, 0, sizeof(idesc));
		idesc.id_fix = nflag ? IGNORE : DONTKNOW;
		if (dofix(&idesc, "CLEAR FLAG") != 0) {
			fs->e2fs_features_incompat = htole32(
			    le32toh(fs->e2fs_features_incompat) &
			    ~EXT2F_INCOMPAT_RECOVER);
			if (ext2fs_sbwrite(&disk, disk.d_sblockloc) == 0)
				fsmodified = 1;
		}
		return;
	}
	if (nflag) {
		pwarn("JOURNAL RECOVERY NEEDED; RUN WITHOUT -n\n");
		uncorrected = 1;
		return;
	}
	switch (ext2fs_journal_replay(&disk, &info)) {
	case 0:
		if (info.ji_trans == 0)
			pwarn("RECOVERY FLAG SET BUT JOURNAL EMPTY\n");
		else
			pwarn("REPLAYED JOURNAL: %u TRANSACTION%s, "
			    "%u BLOCK%s\n", info.ji_trans,
			    info.ji_trans == 1 ? "" : "S", info.ji_blocks,
			    info.ji_blocks == 1 ? "" : "S");
		break;
	case ENXIO:
		pwarn("EXTERNAL JOURNAL; REPLAY NOT SUPPORTED\n");
		uncorrected = 1;
		return;
	default:
		pwarn("JOURNAL UNREADABLE\n");
		memset(&idesc, 0, sizeof(idesc));
		idesc.id_fix = nflag ? IGNORE : DONTKNOW;
		if (dofix(&idesc, "RESET JOURNAL") == 0) {
			uncorrected = 1;
			return;
		}
		if (ext2fs_journal_reset(&disk) != 0) {
			pwarn("JOURNAL RESET FAILED\n");
			uncorrected = 1;
			return;
		}
		pwarn("JOURNAL RESET\n");
		break;
	}

	fs->e2fs_features_incompat = htole32(
	    le32toh(fs->e2fs_features_incompat) & ~EXT2F_INCOMPAT_RECOVER);
	if (ext2fs_sbwrite(&disk, disk.d_sblockloc) == 0)
		fsmodified = 1;
	else
		pwarn("SUPERBLOCK WRITE FAILED\n");
}

int
checkfilesys(const char *filesys)
{
	int ret;

	fsckinit();
	cdevname = filesys;

	switch (setup(filesys)) {
	case 0:
		pwarn("%s: unable to open or verify file system\n", filesys);
		if (preen)
			pfatal("CAN'T CHECK FILE SYSTEM.");
		return (EEXIT);
	case -1:
		pwarn("clean, %ju free blocks, %u free inodes\n",
		    (uintmax_t)fs_fbcount(&disk.d_fs),
		    le32toh(disk.d_fs.e2fs_ficount));
		return (0);
	}

	printf("** Last Mounted %s\n", disk.d_fs.e2fs_fsmnt);
	journal_check();
	pass1();
	pass2();
	pass3();
	pass4();
	pass5();

	/*
	 * A checked filesystem with nothing left uncorrected is clean:
	 * without the bit, the kernel keeps refusing read-write mounts.
	 */
	if (fswritefd >= 0 && uncorrected == 0 &&
	    (le16toh(disk.d_fs.e2fs_state) & E2FS_ISCLEAN) == 0) {
		disk.d_fs.e2fs_state =
		    htole16(le16toh(disk.d_fs.e2fs_state) | E2FS_ISCLEAN);
		if (ext2fs_sbwrite(&disk, disk.d_sblockloc) == 0)
			fsmodified = 1;
		else
			pwarn("SUPERBLOCK WRITE FAILED\n");
	}
	/* In-use counts as e2fsck reports them: total - free from the
	 * superblock counters; n_files/n_blks stay internal to the passes. */
	printf("%ju files, %ju blocks, %ju free\n",
	    (uintmax_t)((uint64_t)disk.d_gcount * le32toh(disk.d_fs.e2fs_ipg) -
		le32toh(disk.d_fs.e2fs_ficount)),
	    (uintmax_t)(fs_bcount(&disk.d_fs) - fs_fbcount(&disk.d_fs)),
	    (uintmax_t)fs_fbcount(&disk.d_fs));
	ckfini(0);
	if (fsmodified)
		printf("***** FILE SYSTEM WAS MODIFIED *****\n");
	/*
	 * Like fsck_ffs: a preen run that fixed everything is a success,
	 * so the boot scripts can rely on the exit status.
	 */
	ret = 0;
	if (fsmodified && !preen)
		ret |= 1;			/* filesystem modified */
	if (uncorrected)
		ret |= 4;			/* errors left uncorrected */
	return (ret);
}

void
usage(void)
{
	(void)fprintf(stderr, "usage: fsck_ext2fs [-b #] [-Cdfnpy] filesys\n");
	exit(EEXIT);
}
