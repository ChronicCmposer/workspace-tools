#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "provenance.h"

#define UNSTAMPED_TAG "v0.0.0"

#define UNSTAMPED_COMMIT "0000000000000000000000000000000000000000"
#define DEFAULT_BRANCH "main"
#define TAG_BUFFER_SIZE 1024
#define COMMIT_BUFFER_SIZE 64
#define ERROR_BUFFER_SIZE 4096

static int emit_unstamped(void)
{
	printf("STABLE_GIT_TAG %s\n", UNSTAMPED_TAG);
	printf("STABLE_GIT_COMMIT %s\n", UNSTAMPED_COMMIT);
	return 0;
}

static int print_usage(const char *program)
{
	fprintf(stderr,
		"workspace_status: usage: %s [--stamped [--branch <name>]]\n",
		program);
	return 2;
}

static int parse_args(int argc, char **argv, const char **branch)
{
	int stamped = 0;
	int saw_branch = 0;
	int index;

	*branch = DEFAULT_BRANCH;
	for (index = 1; index < argc; index++) {
		const char *arg = argv[index];

		if (strcmp(arg, "--stamped") == 0) {
			if (stamped)
				return -1;
			stamped = 1;
			continue;
		}
		if (strcmp(arg, "--branch") == 0) {
			if (saw_branch || index + 1 >= argc)
				return -1;
			*branch = argv[++index];
			saw_branch = 1;
			continue;
		}
		return -1;
	}
	if (!stamped || (*branch)[0] == '\0')
		return -1;
	return 0;
}

static int emit_stamped(const char *branch)
{
	char error[ERROR_BUFFER_SIZE];
	char cwd[PATH_MAX];
	char tag[TAG_BUFFER_SIZE];
	char commit[COMMIT_BUFFER_SIZE];

	if (getcwd(cwd, sizeof(cwd)) == NULL) {
		fprintf(stderr,
			"workspace_status: cannot determine working directory\n");
		return 1;
	}

	error[0] = '\0';
	if (harness_git_init(cwd, branch, error, sizeof(error)) != 0) {
		fprintf(stderr, "workspace_status: %s\n", error);
		harness_git_deinit();
		return 1;
	}

	error[0] = '\0';
	if (harness_git_preflight(error, sizeof(error)) != 0) {
		fprintf(stderr, "workspace_status: %s\n", error);
		harness_git_deinit();
		return 1;
	}

	if (harness_git_stable_tag(tag, sizeof(tag)) != 0) {
		fprintf(stderr,
			"workspace_status: failed to read validated tag\n");
		harness_git_deinit();
		return 1;
	}
	if (harness_git_stable_commit(commit, sizeof(commit)) != 0) {
		fprintf(stderr,
			"workspace_status: failed to read validated commit\n");
		harness_git_deinit();
		return 1;
	}

	printf("STABLE_GIT_TAG %s\n", tag);
	printf("STABLE_GIT_COMMIT %s\n", commit);
	harness_git_deinit();
	return 0;
}

int main(int argc, char **argv)
{
	const char *branch;

	if (argc == 1)
		return emit_unstamped();
	if (parse_args(argc, argv, &branch) != 0)
		return print_usage(argv[0]);
	return emit_stamped(branch);
}
