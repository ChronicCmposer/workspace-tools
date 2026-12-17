#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "provenance.h"
#include "git_bridge.h"

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#define HARNESS_TAG_PREFIX "refs/tags/"
#define HARNESS_DEFAULT_BRANCH "main"
#define HARNESS_HEADS_PREFIX "refs/heads/"
#define HARNESS_OPERATION_ERROR_SIZE 512
#define HARNESS_BRANCH_NAME_SIZE 256

static struct git_bridge_repo *bridge_handle;
static int adapter_initialized;

static int preflight_validated;
static char validated_commit[GIT_BRIDGE_OID_HEX_SIZE];
static char *validated_tag;
static char validated_branch_name[HARNESS_BRANCH_NAME_SIZE];
static char validated_branch_ref[PATH_MAX];

static void write_error(char *error, size_t error_size, const char *fmt, ...)
{
	va_list args;

	if (!error || error_size == 0)
		return;

	va_start(args, fmt);
	vsnprintf(error, error_size, fmt, args);
	va_end(args);
	error[error_size - 1] = '\0';
}

static void clear_error(char *error, size_t error_size)
{
	if (error && error_size > 0)
		error[0] = '\0';
}

static int copy_to_buffer(const char *value, char *out, size_t out_size)
{
	size_t length;

	if (!out || out_size == 0)
		return -1;

	length = strlen(value);
	if (length + 1 > out_size)
		return -1;

	memcpy(out, value, length + 1);
	return 0;
}

static char *dup_string(const char *value)
{
	size_t length = strlen(value) + 1;
	char *copy = malloc(length);

	if (!copy)
		return NULL;
	memcpy(copy, value, length);
	return copy;
}

static void reset_validation_cache(void)
{
	free(validated_tag);
	validated_tag = NULL;
	validated_commit[0] = '\0';
	preflight_validated = 0;
}

static void reset_branch(void)
{
	validated_branch_name[0] = '\0';
	validated_branch_ref[0] = '\0';
}

static int is_valid_branch_name(const char *branch)
{
	size_t length;
	const char *cursor;

	if (!branch || branch[0] == '\0')
		return 0;
	if (strcmp(branch, "@") == 0)
		return 0;
	if (strncmp(branch, HARNESS_HEADS_PREFIX, strlen(HARNESS_HEADS_PREFIX)) == 0)
		return 0;
	if (strncmp(branch, "refs/", strlen("refs/")) == 0)
		return 0;
	if (branch[0] == '-' || branch[0] == '/' || branch[0] == '.')
		return 0;
	length = strlen(branch);
	if (branch[length - 1] == '/' || branch[length - 1] == '.')
		return 0;
	if (length >= strlen(".lock") &&
	    strcmp(branch + length - strlen(".lock"), ".lock") == 0)
		return 0;
	if (strstr(branch, "..") || strstr(branch, "//") ||
	    strstr(branch, "@{"))
		return 0;
	for (cursor = branch; *cursor; cursor++) {
		unsigned char ch = (unsigned char)*cursor;

		if (ch < 0x20 || ch == 0x7f || ch == ' ' || ch == '~' ||
		    ch == '^' || ch == ':' || ch == '?' || ch == '*' ||
		    ch == '[' || ch == '\\')
			return 0;
	}
	return 1;
}

static int set_branch(const char *branch, char *error, size_t error_size)
{
	const char *expected = branch;

	if (!expected || expected[0] == '\0')
		expected = HARNESS_DEFAULT_BRANCH;
	if (!is_valid_branch_name(expected)) {
		write_error(error, error_size, "invalid branch name '%s'",
			    expected);
		return -1;
	}
	if (strlen(expected) >= sizeof(validated_branch_name)) {
		write_error(error, error_size, "branch name '%s' is too long",
			    expected);
		return -1;
	}
	if (snprintf(validated_branch_ref, sizeof(validated_branch_ref),
		     "%s%s", HARNESS_HEADS_PREFIX, expected) >=
	    (int)sizeof(validated_branch_ref)) {
		write_error(error, error_size, "branch name '%s' is too long",
			    expected);
		return -1;
	}
	memcpy(validated_branch_name, expected, strlen(expected) + 1);
	return 0;
}

int harness_git_init(const char *repo_path, const char *branch, char *error,
		     size_t error_size)
{
	clear_error(error, error_size);

	if (!error || error_size == 0)
		return -1;
	if (!repo_path || repo_path[0] == '\0') {
		write_error(error, error_size,
			    "repo_path must be a non-empty path");
		return -1;
	}
	if (adapter_initialized || bridge_handle) {
		write_error(error, error_size,
			    "adapter already initialized; call harness_git_deinit() first");
		return -1;
	}

	reset_validation_cache();
	reset_branch();
	if (set_branch(branch, error, error_size) != 0)
		return -1;
	bridge_handle = git_bridge_open(repo_path, error, error_size);
	if (!bridge_handle) {
		reset_branch();
		return -1;
	}

	adapter_initialized = 1;
	return 0;
}

void harness_git_deinit(void)
{
	adapter_initialized = 0;
	reset_validation_cache();
	reset_branch();
	git_bridge_close(bridge_handle);
	bridge_handle = NULL;
}

struct error_accumulator {
	char *buffer;
	size_t size;
	size_t length;
	int failures;
};

static void errors_init(struct error_accumulator *errors, char *buffer,
			size_t size)
{
	errors->buffer = buffer;
	errors->size = size;
	errors->length = 0;
	errors->failures = 0;
	if (buffer && size > 0)
		buffer[0] = '\0';
}

static void add_error_line(struct error_accumulator *errors, const char *fmt,
			   ...)
{
	va_list args;
	size_t remaining;
	int needed;

	errors->failures++;

	if (!errors->buffer || errors->size == 0)
		return;
	if (errors->length >= errors->size - 1) {
		errors->buffer[errors->size - 1] = '\0';
		return;
	}

	if (errors->length > 0) {
		if (errors->length + 1 >= errors->size)
			return;
		errors->buffer[errors->length++] = '\n';
		errors->buffer[errors->length] = '\0';
	}

	remaining = errors->size - errors->length;
	va_start(args, fmt);
	needed = vsnprintf(errors->buffer + errors->length, remaining, fmt,
			   args);
	va_end(args);

	if (needed < 0) {
		errors->buffer[errors->length] = '\0';
		return;
	}
	if ((size_t)needed >= remaining)
		errors->length = errors->size - 1;
	else
		errors->length += (size_t)needed;
	errors->buffer[errors->length] = '\0';
}

static void check_branch(struct error_accumulator *errors)
{
	char ref_name[PATH_MAX];
	char op_error[HARNESS_OPERATION_ERROR_SIZE];
	int is_symbolic = 0;

	op_error[0] = '\0';
	if (git_bridge_head_symbolic(bridge_handle, &is_symbolic, ref_name,
				     sizeof(ref_name), op_error,
				     sizeof(op_error)) < 0) {
		add_error_line(errors, "%s",
			       op_error[0] ? op_error :
					     "cannot read HEAD symbolic reference");
		return;
	}

	if (!is_symbolic) {
		add_error_line(errors, "HEAD is detached; expected branch '%s'",
			       validated_branch_name);
		return;
	}

	if (strcmp(ref_name, validated_branch_ref) != 0) {
		const char *branch_name = ref_name;

		if (strncmp(branch_name, HARNESS_HEADS_PREFIX,
			    strlen(HARNESS_HEADS_PREFIX)) == 0)
			branch_name += strlen(HARNESS_HEADS_PREFIX);
		add_error_line(errors, "current branch is '%s'; expected '%s'",
			       branch_name, validated_branch_name);
	}
}

static int is_release_version_tag(const char *name)
{
	const char *cursor;
	int component;

	if (!name || name[0] != 'v')
		return 0;
	cursor = name + 1;
	for (component = 0; component < 3; component++) {
		const char *start = cursor;

		while (*cursor >= '0' && *cursor <= '9')
			cursor++;
		if (cursor == start)
			return 0;
		if (component < 2) {
			if (*cursor != '.')
				return 0;
			cursor++;
		}
	}
	return *cursor == '\0';
}

static void check_head_tag(struct error_accumulator *errors,
			   const char *head_hex, char **out_tag,
			   char out_tag_oid[GIT_BRIDGE_OID_HEX_SIZE])
{
	struct git_bridge_tag_list tags;
	char op_error[HARNESS_OPERATION_ERROR_SIZE];
	size_t i;
	size_t total;
	char *names;
	char *cursor;

	memset(&tags, 0, sizeof(tags));
	op_error[0] = '\0';

	if (git_bridge_tags_at_head(bridge_handle, head_hex, &tags, op_error,
				    sizeof(op_error)) < 0) {
		add_error_line(errors, "%s",
			       op_error[0] ? op_error : "failed to iterate tags");
		git_bridge_tags_free(&tags);
		return;
	}

	if (tags.count == 0) {
		add_error_line(errors,
			       "no tag points at HEAD; expected exactly one annotated tag");
	} else if (tags.count > 1) {
		total = 1;
		for (i = 0; i < tags.count; i++)
			total += strlen(tags.items[i].name) + (i > 0 ? 2 : 0);
		names = malloc(total);
		if (!names) {
			add_error_line(errors, "out of memory");
		} else {
			cursor = names;
			for (i = 0; i < tags.count; i++) {
				size_t name_length =
					strlen(tags.items[i].name);

				if (i > 0) {
					*cursor++ = ',';
					*cursor++ = ' ';
				}
				memcpy(cursor, tags.items[i].name,
				       name_length);
				cursor += name_length;
			}
			*cursor = '\0';
			add_error_line(errors,
				       "multiple tags point at HEAD (%s); expected exactly one annotated tag",
				       names);
			free(names);
		}
	} else if (!tags.items[0].is_annotated) {
		add_error_line(errors,
			       "tag '%s' is a lightweight tag; expected an annotated tag",
			       tags.items[0].name);
	} else if (!is_release_version_tag(tags.items[0].name)) {
		add_error_line(errors,
			       "tag '%s' is not a vX.Y.Z release tag",
			       tags.items[0].name);
	} else {
		char *copy = dup_string(tags.items[0].name);

		if (!copy) {
			add_error_line(errors, "out of memory");
		} else {
			*out_tag = copy;
			memcpy(out_tag_oid, tags.items[0].oid,
			       GIT_BRIDGE_OID_HEX_SIZE);
		}
	}

	git_bridge_tags_free(&tags);
}

static void check_worktree_is_clean(struct error_accumulator *errors)
{
	struct git_bridge_status status;
	char op_error[1024];
	int result;

	memset(&status, 0, sizeof(status));
	op_error[0] = '\0';
	result = git_bridge_worktree_status(bridge_handle, &status, op_error,
					    sizeof(op_error));
	if (status.is_bare)
		return;

	if (status.collected &&
	    (status.tracked_changes > 0 || status.untracked_files > 0)) {
		add_error_line(errors,
			       "working tree is not clean: %d tracked change(s), %d untracked file(s)",
			       status.tracked_changes,
			       status.untracked_files);
	}

	if (result < 0) {
		add_error_line(errors, "%s",
			       op_error[0] ? op_error :
					     "unable to inspect worktree status");
	}
}

static const char *find_remote_ref(
	const struct git_bridge_remote_refs *refs, const char *name)
{
	size_t i;

	for (i = 0; i < refs->count; i++) {
		if (strcmp(refs->items[i].name, name) == 0)
			return refs->items[i].oid;
	}
	return NULL;
}

static void check_remote_refs(struct error_accumulator *errors,
			      const char *remote_name,
			      const struct git_bridge_remote_refs *refs,
			      const char *expected_head, int have_head,
			      const char *tag_name, const char *tag_ref,
			      const char *peeled_ref,
			      const char *expected_tag, int have_tag)
{
	const char *actual;

	if (have_head) {
		actual = find_remote_ref(refs, validated_branch_ref);
		if (!actual) {
			add_error_line(errors, "remote '%s': missing ref %s",
				       remote_name, validated_branch_ref);
		} else if (strcmp(actual, expected_head) != 0) {
			add_error_line(errors,
				       "remote '%s': %s is %s; expected %s",
				       remote_name, validated_branch_ref,
				       actual, expected_head);
		}
	}

	if (!tag_name || !have_tag)
		return;

	actual = find_remote_ref(refs, tag_ref);
	if (!actual) {
		add_error_line(errors, "remote '%s': missing ref %s%s",
			       remote_name, HARNESS_TAG_PREFIX, tag_name);
	} else if (strcmp(actual, expected_tag) != 0) {
		add_error_line(errors,
			       "remote '%s': %s%s is %s; expected annotated tag object %s",
			       remote_name, HARNESS_TAG_PREFIX, tag_name,
			       actual, expected_tag);
	}

	if (!have_head)
		return;

	actual = find_remote_ref(refs, peeled_ref);
	if (!actual) {
		add_error_line(errors,
			       "remote '%s': missing peeled ref %s%s^{}",
			       remote_name, HARNESS_TAG_PREFIX, tag_name);
	} else if (strcmp(actual, expected_head) != 0) {
		add_error_line(errors,
			       "remote '%s': %s%s^{} is %s; expected %s",
			       remote_name, HARNESS_TAG_PREFIX, tag_name,
			       actual, expected_head);
	}
}

static void check_remotes(struct error_accumulator *errors,
			  const char *head_hex, int have_head,
			  const char *tag_name, const char *tag_oid,
			  int have_tag)
{
	struct git_bridge_remote_list remotes;
	char op_error[HARNESS_OPERATION_ERROR_SIZE];
	char tag_ref[PATH_MAX];
	char peeled_ref[PATH_MAX];
	int tag_ref_ok = 1;
	size_t i;

	memset(&remotes, 0, sizeof(remotes));
	op_error[0] = '\0';
	tag_ref[0] = '\0';
	peeled_ref[0] = '\0';

	if (tag_name) {
		int written = snprintf(tag_ref, sizeof(tag_ref), "%s%s",
				       HARNESS_TAG_PREFIX, tag_name);

		if (written < 0 || (size_t)written >= sizeof(tag_ref)) {
			tag_ref_ok = 0;
		} else {
			written = snprintf(peeled_ref, sizeof(peeled_ref),
					   "%s^{}", tag_ref);
			if (written < 0 ||
			    (size_t)written >= sizeof(peeled_ref))
				tag_ref_ok = 0;
		}
	}

	if (git_bridge_list_remotes(bridge_handle, &remotes, op_error,
				    sizeof(op_error)) < 0) {
		add_error_line(errors, "%s",
			       op_error[0] ? op_error :
					     "failed to enumerate configured remotes");
		git_bridge_remotes_free(&remotes);
		return;
	}

	if (remotes.count == 0) {
		add_error_line(errors,
			       "no configured remotes; expected at least one");
		git_bridge_remotes_free(&remotes);
		return;
	}

	for (i = 0; i < remotes.count; i++) {
		const struct git_bridge_remote *entry = &remotes.items[i];
		struct git_bridge_remote_refs refs;
		char reason[HARNESS_OPERATION_ERROR_SIZE];

		if (entry->fetch_url_count != 1) {
			add_error_line(errors,
				       "remote '%s' has %zu fetch URLs; expected exactly one",
				       entry->name, entry->fetch_url_count);
			continue;
		}
		if (!tag_ref_ok) {
			add_error_line(errors,
				       "remote '%s' query failed: tag name is too long to query",
				       entry->name);
			continue;
		}

		memset(&refs, 0, sizeof(refs));
		reason[0] = '\0';
		if (git_bridge_query_remote_refs(bridge_handle, entry->name,
						 &refs, reason,
						 sizeof(reason)) < 0) {
			if (reason[0])
				add_error_line(errors,
					       "remote '%s' query failed: %s",
					       entry->name, reason);
			else
				add_error_line(errors,
					       "remote '%s' query failed",
					       entry->name);
			git_bridge_remote_refs_free(&refs);
			continue;
		}

		check_remote_refs(errors, entry->name, &refs, head_hex,
				  have_head, tag_name, tag_ref, peeled_ref,
				  tag_oid, have_tag);
		git_bridge_remote_refs_free(&refs);
	}

	git_bridge_remotes_free(&remotes);
}

int harness_git_preflight(char *error, size_t error_size)
{
	struct error_accumulator errors;
	char commit_hex[GIT_BRIDGE_OID_HEX_SIZE];
	char tag_oid[GIT_BRIDGE_OID_HEX_SIZE];
	char op_error[HARNESS_OPERATION_ERROR_SIZE];
	char *tag_name = NULL;
	int have_head = 0;
	int have_tag = 0;

	reset_validation_cache();
	clear_error(error, error_size);

	if (!error || error_size == 0)
		return -1;
	if (!adapter_initialized || !bridge_handle) {
		write_error(error, error_size,
			    "adapter is not initialized; call harness_git_init() first");
		return -1;
	}

	commit_hex[0] = '\0';
	tag_oid[0] = '\0';
	errors_init(&errors, error, error_size);

	check_branch(&errors);

	op_error[0] = '\0';
	if (git_bridge_resolve_head(bridge_handle, commit_hex,
				    sizeof(commit_hex), op_error,
				    sizeof(op_error)) < 0) {
		commit_hex[0] = '\0';
		add_error_line(&errors, "%s",
			       op_error[0] ? op_error :
					     "cannot resolve HEAD to a commit");
	} else {
		have_head = 1;
		check_head_tag(&errors, commit_hex, &tag_name, tag_oid);
		have_tag = tag_name != NULL;
	}

	check_worktree_is_clean(&errors);
	check_remotes(&errors, commit_hex, have_head, tag_name, tag_oid,
		      have_tag);

	if (errors.failures > 0 || commit_hex[0] == '\0' || !tag_name) {
		if (errors.failures == 0)
			add_error_line(&errors, "preflight failed");
		free(tag_name);
		reset_validation_cache();
		return -1;
	}

	memcpy(validated_commit, commit_hex, strlen(commit_hex) + 1);
	validated_tag = tag_name;
	preflight_validated = 1;
	return 0;
}

int harness_git_stable_commit(char *out, size_t out_size)
{
	if (out && out_size > 0)
		out[0] = '\0';
	if (!out || out_size == 0)
		return -1;
	if (!adapter_initialized || !preflight_validated)
		return -1;

	return copy_to_buffer(validated_commit, out, out_size);
}

int harness_git_stable_tag(char *out, size_t out_size)
{
	if (out && out_size > 0)
		out[0] = '\0';
	if (!out || out_size == 0)
		return -1;
	if (!adapter_initialized || !preflight_validated || !validated_tag)
		return -1;

	return copy_to_buffer(validated_tag, out, out_size);
}
