/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-06
 * SPDX-License-Identifier: MIT
 */

/*
 * Mount-time recovery of a dirty V4 journal, run only when the mount asks
 * for it. It completes outstanding extent frees, reclaims open unlinked
 * inodes, writes the replayed metadata home and appends a clean record.
 * Each step is a checkpoint published to the journal before the next is
 * planned, so an interrupted recovery resumes from the journal itself.
 * See doc/design/xfs-v4.md.
 */
#include <sys/blkdev.h>
#include <sys/errno.h>
#include <sys/systm.h>

#include "fs/xfs/xfs.h"

/* Each round completes intents or reclaims orphans; more means a cycle. */
#define RECOVER_ROUNDS  4096

static int
rebuild_free(struct xfs_recovery *r, void *arg, const struct xfs_log_vector **vectors,
    size_t *count)
{
        return xfs_recovery_prepare_free(r, arg, vectors, count);
}

static int
rebuild_orphans(struct xfs_recovery *r, void *arg, const struct xfs_log_vector **vectors,
    size_t *count)
{
        return xfs_recovery_prepare_orphans(r, arg, vectors, count);
}

/*
 * A crash during an earlier recovery can leave a checkpoint body whose
 * header was never written. Only the planner that built it reproduces it,
 * so try each; the resume itself verifies the body before publishing.
 */
static int
resume_recovery(struct xfs_mount *xm, struct xfs_recovery **out)
{
        struct xfs_replay_free *extent = NULL;
        struct xfs_replay_orphans *orphan = NULL;
        int error;

        error = xfs_recovery_resume_checkpoint(xm, rebuild_free, &extent, out);
        xfs_recovery_free_extent_plan(extent);
        if (error == 0 || error == EALREADY)
                return error;
        error = xfs_recovery_resume_checkpoint(xm, rebuild_orphans, &orphan, out);
        xfs_recovery_free_orphan_plan(orphan);
        return error;
}

static int
complete_frees(struct xfs_recovery *r)
{
        do {
                struct xfs_replay_free *plan = NULL;
                const struct xfs_log_vector *vectors;
                size_t count;
                int error = xfs_recovery_prepare_free(r, &plan, &vectors, &count);

                if (error == 0)
                        error = xfs_recovery_publish_checkpoint(r, vectors, count);
                xfs_recovery_free_extent_plan(plan);
                if (error != 0)
                        return error;
        } while (r->free_remaining);
        return 0;
}

static int
reclaim_orphans(struct xfs_recovery *r)
{
        struct xfs_replay_orphans *plan = NULL;
        const struct xfs_log_vector *vectors;
        size_t count;
        int error = xfs_recovery_prepare_orphans(r, &plan, &vectors, &count);

        if (error == 0)
                error = xfs_recovery_publish_checkpoint(r, vectors, count);
        xfs_recovery_free_orphan_plan(plan);
        return error;
}

int
xfs_recover(struct xfs_mount *xm)
{
        struct xfs_recovery *r = NULL;
        struct xfs_replay_buffers *redo = NULL;
        int error = xfs_recovery_begin(xm, &r);

        /* A clean journal needs nothing. */
        if (error == EALREADY)
                return 0;
        /*
         * Begin found sectors past the head. If they are not a recovery
         * checkpoint of ours that resume can finish, they are a body that a
         * writer never published, and recovery starts from the head before
         * them.
         */
        if (error == EIO && (error = resume_recovery(xm, &r)) != 0) {
                error = xfs_recovery_begin_unpublished(xm, &r);
                if (error == EALREADY)
                        return 0;
        }
        if (error != 0)
                return error;
        for (unsigned round = 0;; round++) {
                if (round == RECOVER_ROUNDS) {
                        error = EIO;
                        break;
                }
                error = xfs_recovery_stage_buffers(r, &redo);
                if (error != EOPNOTSUPP)
                        break;
                /* Frees come first: orphan reclaim needs none outstanding. */
                if (r->pending_deferred)
                        error = complete_frees(r);
                else if (r->pending_orphans)
                        error = reclaim_orphans(r);
                /* Anything else that staging refused stays EOPNOTSUPP. */
                if (error != 0)
                        break;
        }
        if (error == 0) {
                size_t count;
                const struct xfs_recovery_write *writes = xfs_recovery_buffer_writes(redo, &count);

                error = xfs_recovery_write(r, writes, count);
        }
        if (redo != NULL)
                xfs_recovery_free_buffers(redo);
        xfs_recovery_end(r);
        return error;
}
