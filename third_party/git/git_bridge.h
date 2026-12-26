#ifndef GIT_BRIDGE_H
#define GIT_BRIDGE_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif


#define GIT_BRIDGE_OID_HEX_MAX 64
#define GIT_BRIDGE_OID_HEX_SIZE (GIT_BRIDGE_OID_HEX_MAX + 1)

struct git_bridge_repo;

struct git_bridge_tag {
    char *name;
    char oid[GIT_BRIDGE_OID_HEX_SIZE];
    char peeled_oid[GIT_BRIDGE_OID_HEX_SIZE];
    int is_annotated;
};

struct git_bridge_tag_list {
    struct git_bridge_tag *items;
    size_t count;
};

struct git_bridge_status {
    int is_bare;
    int collected;
    int tracked_changes;
    int untracked_files;
};

struct git_bridge_remote {
    char *name;
    char **fetch_urls;
    size_t fetch_url_count;
};

struct git_bridge_remote_list {
    struct git_bridge_remote *items;
    size_t count;
};

struct git_bridge_remote_ref {
    char *name;
    char oid[GIT_BRIDGE_OID_HEX_SIZE];
};

struct git_bridge_remote_refs {
    struct git_bridge_remote_ref *items;
    size_t count;
};


struct git_bridge_repo *git_bridge_open(const char *repo_path, char *error,
                                        size_t error_size);


void git_bridge_close(struct git_bridge_repo *repo);


int git_bridge_head_symbolic(struct git_bridge_repo *repo, int *is_symbolic,
                             char *ref_name, size_t ref_name_size,
                             char *error, size_t error_size);


int git_bridge_resolve_head(struct git_bridge_repo *repo, char *out_oid,
                            size_t out_oid_size, char *error,
                            size_t error_size);


int git_bridge_tags_at_head(struct git_bridge_repo *repo, const char *head_oid,
                            struct git_bridge_tag_list *out, char *error,
                            size_t error_size);
void git_bridge_tags_free(struct git_bridge_tag_list *list);

int git_bridge_list_tags(struct git_bridge_repo *repo,
                         struct git_bridge_tag_list *out, char *error,
                         size_t error_size);

int git_bridge_tag_reachable_from_head(struct git_bridge_repo *repo,
                                       const char *tag_name, int *reachable,
                                       char *error, size_t error_size);

int git_bridge_create_annotated_tag(struct git_bridge_repo *repo,
                                    const char *tag_name, const char *message,
                                    char *error, size_t error_size);

int git_bridge_push_tag(struct git_bridge_repo *repo, const char *remote_name,
                        const char *tag_name, char *error,
                        size_t error_size);

int git_bridge_worktree_status(struct git_bridge_repo *repo,
                               struct git_bridge_status *out, char *error,
                               size_t error_size);


int git_bridge_list_remotes(struct git_bridge_repo *repo,
                            struct git_bridge_remote_list *out, char *error,
                            size_t error_size);
void git_bridge_remotes_free(struct git_bridge_remote_list *list);


int git_bridge_query_remote_refs(struct git_bridge_repo *repo,
                                 const char *remote_name,
                                 struct git_bridge_remote_refs *out,
                                 char *error, size_t error_size);
void git_bridge_remote_refs_free(struct git_bridge_remote_refs *refs);

#ifdef __cplusplus
}
#endif

#endif
