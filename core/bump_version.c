#define _GNU_SOURCE

#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "git_bridge.h"

#define ERROR_BUFFER_SIZE 4096
#define TAG_BUFFER_SIZE 128
#define PATH_BUFFER_SIZE 4096
#define OID_HEX_SIZE 65

static void report(const char *fmt, ...)
{
	va_list args;

	fprintf(stderr, "bump_version: ");
	va_start(args, fmt);
	vfprintf(stderr, fmt, args);
	va_end(args);
	fprintf(stderr, "\n");
}

static int print_usage(const char *program)
{
	fprintf(stderr,
		"usage: %s [--branch <name>] [--message-prefix <text>] [major|minor|patch]\n",
		program);
	return 1;
}

static int parse_version(const char *tag, unsigned long long *major,
			 unsigned long long *minor,
			 unsigned long long *patch)
{
	const char *cursor;
	unsigned long long values[3];
	int component;

	if (!tag || tag[0] != 'v')
		return -1;
	cursor = tag + 1;
	for (component = 0; component < 3; component++) {
		const char *start = cursor;
		unsigned long long value = 0;

		while (*cursor >= '0' && *cursor <= '9') {
			unsigned digit = (unsigned)(*cursor - '0');

			if (value > (ULLONG_MAX - digit) / 10)
				return -1;
			value = value * 10 + digit;
			cursor++;
		}
		if (cursor == start)
			return -1;
		values[component] = value;
		if (component < 2) {
			if (*cursor != '.')
				return -1;
			cursor++;
		}
	}
	if (*cursor != '\0')
		return -1;
	*major = values[0];
	*minor = values[1];
	*patch = values[2];
	return 0;
}

static int version_is_greater(unsigned long long major,
			      unsigned long long minor,
			      unsigned long long patch,
			      unsigned long long best_major,
			      unsigned long long best_minor,
			      unsigned long long best_patch)
{
	if (major != best_major)
		return major > best_major;
	if (minor != best_minor)
		return minor > best_minor;
	return patch > best_patch;
}

static int is_valid_level(const char *level)
{
	return strcmp(level, "major") == 0 || strcmp(level, "minor") == 0 ||
	       strcmp(level, "patch") == 0;
}

int main(int argc, char **argv)
{
	const char *workspace = getenv("BUILD_WORKSPACE_DIRECTORY");
	const char *branch = "main";
	const char *message_prefix = "Release";
	const char *level = NULL;
	struct git_bridge_repo *repo = NULL;
	struct git_bridge_remote_list remotes;
	struct git_bridge_tag_list tags;
	char error[ERROR_BUFFER_SIZE];
	char local_head[OID_HEX_SIZE];
	char branch_ref[PATH_BUFFER_SIZE];
	char old_tag[TAG_BUFFER_SIZE];
	char new_tag[TAG_BUFFER_SIZE];
	char tag_message[TAG_BUFFER_SIZE + 256];
	unsigned long long major;
	unsigned long long minor;
	unsigned long long patch;
	unsigned long long old_major = 0;
	unsigned long long old_minor = 0;
	unsigned long long old_patch = 0;
	int have_old_tag = 0;
	int is_symbolic = 0;
	int reachable = 0;
	int exit_code = 1;
	size_t index;
	int argi;

	memset(&remotes, 0, sizeof(remotes));
	memset(&tags, 0, sizeof(tags));
	old_tag[0] = '\0';
	new_tag[0] = '\0';
	local_head[0] = '\0';
	branch_ref[0] = '\0';

	for (argi = 1; argi < argc; argi++) {
		const char *argument = argv[argi];

		if (strcmp(argument, "--branch") == 0) {
			if (argi + 1 >= argc)
				return print_usage(argv[0]);
			branch = argv[++argi];
			if (branch[0] == '\0')
				return print_usage(argv[0]);
		} else if (strcmp(argument, "--message-prefix") == 0) {
			if (argi + 1 >= argc)
				return print_usage(argv[0]);
			message_prefix = argv[++argi];
		} else if (strcmp(argument, "--help") == 0 ||
			   strcmp(argument, "-h") == 0) {
			print_usage(argv[0]);
			return 0;
		} else if (argument[0] == '-') {
			return print_usage(argv[0]);
		} else if (!level) {
			level = argument;
		} else {
			return print_usage(argv[0]);
		}
	}
	if (!level)
		level = "patch";
	if (!is_valid_level(level))
		return print_usage(argv[0]);

	if (snprintf(branch_ref, sizeof(branch_ref), "refs/heads/%s", branch) >=
	    (int)sizeof(branch_ref)) {
		report("branch name is too long");
		return 1;
	}
	if (workspace && *workspace && chdir(workspace) != 0) {
		report("cannot change to BUILD_WORKSPACE_DIRECTORY '%s'",
		       workspace);
		return 1;
	}

	repo = git_bridge_open(".", error, sizeof(error));
	if (!repo) {
		report("%s", error[0] ? error : "not a git repository");
		return 1;
	}

	{
		struct git_bridge_status status;

		memset(&status, 0, sizeof(status));
		error[0] = '\0';
		if (git_bridge_worktree_status(repo, &status, error,
					       sizeof(error)) < 0) {
			report("%s",
			       error[0] ? error :
					  "cannot inspect working tree");
			goto cleanup;
		}
		if (!status.is_bare &&
		    (status.tracked_changes > 0 || status.untracked_files > 0)) {
			report("uncommitted changes — commit or stash them first");
			goto cleanup;
		}
	}

	error[0] = '\0';
	if (git_bridge_head_symbolic(repo, &is_symbolic, local_head,
				     sizeof(local_head), error,
				     sizeof(error)) < 0) {
		report("%s", error[0] ? error :
				       "cannot read HEAD symbolic reference");
		goto cleanup;
	}
	if (!is_symbolic) {
		report("must be on branch '%s' to bump versions (HEAD is detached)",
		       branch);
		goto cleanup;
	}
	if (strcmp(local_head, branch_ref) != 0) {
		const char *current = local_head;

		if (strncmp(current, "refs/heads/", strlen("refs/heads/")) == 0)
			current += strlen("refs/heads/");
		report("must be on branch '%s' to bump versions (currently on '%s')",
		       branch, current);
		goto cleanup;
	}

	error[0] = '\0';
	if (git_bridge_resolve_head(repo, local_head, sizeof(local_head),
				    error, sizeof(error)) < 0) {
		report("%s", error[0] ? error : "cannot resolve HEAD");
		goto cleanup;
	}

	error[0] = '\0';
	if (git_bridge_list_remotes(repo, &remotes, error,
				    sizeof(error)) < 0) {
		report("%s",
		       error[0] ? error : "cannot list configured remotes");
		goto cleanup;
	}
	if (remotes.count == 0) {
		report("no configured remotes; expected at least one");
		goto cleanup;
	}
	for (index = 0; index < remotes.count; index++) {
		const char *remote = remotes.items[index].name;
		struct git_bridge_remote_refs refs;
		size_t ref_index;
		const char *remote_oid = NULL;

		memset(&refs, 0, sizeof(refs));
		error[0] = '\0';
		if (git_bridge_query_remote_refs(repo, remote, &refs, error,
						 sizeof(error)) < 0) {
			report("remote '%s': %s", remote,
			       error[0] ? error :
					  "cannot query remote branch");
			git_bridge_remote_refs_free(&refs);
			goto cleanup;
		}
		for (ref_index = 0; ref_index < refs.count; ref_index++) {
			if (strcmp(refs.items[ref_index].name, branch_ref) == 0) {
				remote_oid = refs.items[ref_index].oid;
				break;
			}
		}
		if (!remote_oid) {
			report("remote '%s': missing branch '%s'", remote,
			       branch);
			git_bridge_remote_refs_free(&refs);
			goto cleanup;
		}
		if (strcmp(remote_oid, local_head) != 0) {
			report("remote '%s': branch '%s' is at %s; local HEAD is %s",
			       remote, branch, remote_oid, local_head);
			git_bridge_remote_refs_free(&refs);
			goto cleanup;
		}
		git_bridge_remote_refs_free(&refs);
	}

	error[0] = '\0';
	if (git_bridge_list_tags(repo, &tags, error, sizeof(error)) < 0) {
		report("%s", error[0] ? error : "cannot list version tags");
		goto cleanup;
	}
	for (index = 0; index < tags.count; index++) {
		unsigned long long candidate_major;
		unsigned long long candidate_minor;
		unsigned long long candidate_patch;

		if (parse_version(tags.items[index].name, &candidate_major,
				  &candidate_minor, &candidate_patch) != 0)
			continue;
		if (!have_old_tag ||
		    version_is_greater(candidate_major, candidate_minor,
				       candidate_patch, old_major, old_minor,
				       old_patch)) {
			if (strlen(tags.items[index].name) >= sizeof(old_tag)) {
				report("latest tag name is too long");
				goto cleanup;
			}
			strcpy(old_tag, tags.items[index].name);
			old_major = candidate_major;
			old_minor = candidate_minor;
			old_patch = candidate_patch;
			have_old_tag = 1;
		}
	}
	if (!have_old_tag) {
		report("no tag found to bump from — create the first one manually");
		goto cleanup;
	}

	error[0] = '\0';
	if (git_bridge_tag_reachable_from_head(repo, old_tag, &reachable, error,
					       sizeof(error)) < 0) {
		report("%s", error[0] ? error :
				       "cannot check latest tag reachability");
		goto cleanup;
	}
	if (!reachable) {
		report("latest tag '%s' is not reachable from HEAD — refusing to bump from a tag on another branch",
		       old_tag);
		goto cleanup;
	}

	major = old_major;
	minor = old_minor;
	patch = old_patch;
	if (strcmp(level, "major") == 0) {
		if (major == ULLONG_MAX) {
			report("version overflow");
			goto cleanup;
		}
		major++;
		minor = 0;
		patch = 0;
	} else if (strcmp(level, "minor") == 0) {
		if (minor == ULLONG_MAX) {
			report("version overflow");
			goto cleanup;
		}
		minor++;
		patch = 0;
	} else {
		if (patch == ULLONG_MAX) {
			report("version overflow");
			goto cleanup;
		}
		patch++;
	}
	if (snprintf(new_tag, sizeof(new_tag), "v%llu.%llu.%llu", major,
		     minor, patch) >= (int)sizeof(new_tag)) {
		report("new tag name is too long");
		goto cleanup;
	}
	for (index = 0; index < tags.count; index++) {
		if (strcmp(tags.items[index].name, new_tag) == 0) {
			report("tag '%s' already exists", new_tag);
			goto cleanup;
		}
	}
	if (snprintf(tag_message, sizeof(tag_message), "%s %s",
		     message_prefix, new_tag) >= (int)sizeof(tag_message)) {
		report("tag message is too long");
		goto cleanup;
	}

	error[0] = '\0';
	if (git_bridge_create_annotated_tag(repo, new_tag, tag_message, error,
					    sizeof(error)) < 0) {
		report("%s", error[0] ? error :
				       "cannot create annotated tag");
		goto cleanup;
	}

	printf("bumping %s -> %s (%s)\n", old_tag, new_tag, level);
	{
		int failures = 0;

		for (index = 0; index < remotes.count; index++) {
			const char *remote = remotes.items[index].name;

			error[0] = '\0';
			if (git_bridge_push_tag(repo, remote, new_tag, error,
						sizeof(error)) < 0) {
				report("remote '%s': %s", remote,
				       error[0] ? error :
						  "cannot push tag");
				failures++;
			} else {
				printf("pushed %s to %s\n", new_tag, remote);
			}
		}
		if (failures > 0) {
			report("tagged %s locally but failed to push to %d remote(s)",
			       new_tag, failures);
			goto cleanup;
		}
	}
	printf("tagged and pushed %s\n", new_tag);
	exit_code = 0;

cleanup:
	git_bridge_tags_free(&tags);
	git_bridge_remotes_free(&remotes);
	if (repo)
		git_bridge_close(repo);
	return exit_code;
}
