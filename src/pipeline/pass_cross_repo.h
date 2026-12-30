/*
 * pass_cross_repo.h — Cross-repo intelligence: match Routes, Channels, and
 * async topics across indexed projects to create CROSS_* edges.
 */
#ifndef CBM_PASS_CROSS_REPO_H
#define CBM_PASS_CROSS_REPO_H

#include "store/store.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Result of a cross-repo matching run. */
typedef struct {
    int http_edges;    /* CROSS_HTTP_CALLS edges created */
    int async_edges;   /* CROSS_ASYNC_CALLS edges created */
    int channel_edges; /* CROSS_CHANNEL edges created */
    int grpc_edges;    /* CROSS_GRPC_CALLS edges created */
    int graphql_edges; /* CROSS_GRAPHQL_CALLS edges created */
    int trpc_edges;    /* CROSS_TRPC_CALLS edges created */
    int projects_scanned;
    double elapsed_ms;
    bool failed;     /* source/target validation, the source open, or every target
                      * (busy, gone or not writable) failed; no write happened */
    bool no_targets; /* failed: nothing but the source project resolved (upstream #1133) */
} cbm_cross_repo_result_t;

/* Run cross-repo matching for `project` against `target_projects`.
 * If target_count == 1 and target_projects[0] == "*", matches against all
 * indexed projects. Writes CROSS_* edges bidirectionally into both the
 * source and target project DBs.
 *
 * Each pair of projects is matched in both directions, so the result does not
 * depend on which side the run starts from. An edge that reaches several far
 * ends (two consumers of one route, several callers) names the first in its
 * top-level properties and all of them in a "targets" array.
 *
 * `project` and every named target must already be indexed. A named target
 * that is missing or unusable (pre-#768 schema), or a target list that
 * resolves to nothing but `project`, sets `failed` before any CROSS_* edge is
 * deleted; a "*" wildcard skips unusable stores. A target whose reader gate
 * is held exclusive (a cache sweep moving it), or whose links could not be
 * written, is skipped and keeps its existing CROSS_* edges; edges toward
 * projects the run did not target are removed. When no target was matched,
 * `failed` is set and nothing is written.
 * Returns result with edge counts. */
cbm_cross_repo_result_t cbm_cross_repo_match(const char *project, const char **target_projects,
                                             int target_count);

/* Called with the path of every project database a cbm_cross_repo_match pass
 * opened (the source and each target), so the caller can record their use
 * for the cache expiry. NULL clears. Set once; not per call. */
void cbm_cross_repo_set_usage_hook(void (*hook)(const char *db_path));

#ifdef __cplusplus
}
#endif

#endif /* CBM_PASS_CROSS_REPO_H */
