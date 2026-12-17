#ifndef GIT_PROVENANCE_H
#define GIT_PROVENANCE_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif


int harness_git_init(const char *repo_path, const char *branch, char *error,
                     size_t error_size);
int harness_git_preflight(char *error, size_t error_size);
int harness_git_stable_commit(char *out, size_t out_size);
int harness_git_stable_tag(char *out, size_t out_size);
void harness_git_deinit(void);

#ifdef __cplusplus
}
#endif

#endif
