#define _GNU_SOURCE

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define BUMP_PATH_MAX 4096
#define TEST_OUTPUT_SIZE 65536

static char *bump_binary;
static char *git_binary;
static char *temp_root;
static char *original_path;

#define CHECK(cond, ...) do { \
	if (!(cond)) { \
		fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
		fprintf(stderr, __VA_ARGS__); \
		fprintf(stderr, "\\n"); \
		return -1; \
	} \
} while (0)

static int join_path(char *dst, size_t size, const char *parent,
		     const char *child)
{
	int written = snprintf(dst, size, "%s/%s", parent, child);

	return written >= 0 && (size_t)written < size ? 0 : -1;
}

static int write_file(const char *path, const char *content)
{
	FILE *file = fopen(path, "wb");
	size_t length = strlen(content);
	int ok;

	if (!file)
		return -1;
	ok = fwrite(content, 1, length, file) == length;
	if (fclose(file) != 0)
		ok = 0;
	return ok ? 0 : -1;
}

static void remove_tree(const char *path)
{
	struct stat info;

	if (lstat(path, &info) < 0)
		return;
	if (!S_ISDIR(info.st_mode)) {
		unlink(path);
		return;
	}
	{
		DIR *dir = opendir(path);
		struct dirent *entry;

		if (dir) {
			while ((entry = readdir(dir)) != NULL) {
				char child[BUMP_PATH_MAX];

				if (strcmp(entry->d_name, ".") == 0 ||
				    strcmp(entry->d_name, "..") == 0)
					continue;
				if (join_path(child, sizeof(child), path,
					      entry->d_name) == 0)
					remove_tree(child);
			}
			closedir(dir);
		}
	}
	rmdir(path);
}

static char *make_temp_dir(const char *parent, const char *prefix)
{
	size_t size = strlen(parent) + strlen(prefix) + 16;
	char *path = malloc(size);

	if (!path)
		return NULL;
	snprintf(path, size, "%s/%sXXXXXX", parent, prefix);
	if (!mkdtemp(path)) {
		free(path);
		return NULL;
	}
	return path;
}

static int run_process(const char *program, char *const argv[],
		       char *out, size_t out_size, int *exit_code)
{
	int pipefd[2];
	pid_t pid;
	size_t total = 0;
	int status;

	if (out && out_size > 0)
		out[0] = '\0';
	if (exit_code)
		*exit_code = -1;
	if (pipe(pipefd) != 0)
		return -1;
	pid = fork();
	if (pid < 0) {
		close(pipefd[0]);
		close(pipefd[1]);
		return -1;
	}
	if (pid == 0) {
		int devnull;

		close(pipefd[0]);
		devnull = open("/dev/null", O_RDONLY);
		if (devnull >= 0) {
			dup2(devnull, STDIN_FILENO);
			close(devnull);
		}
		dup2(pipefd[1], STDOUT_FILENO);
		dup2(pipefd[1], STDERR_FILENO);
		close(pipefd[1]);
		execv(program, argv);
		_exit(127);
	}
	close(pipefd[1]);
	for (;;) {
		char buffer[4096];
		ssize_t count = read(pipefd[0], buffer, sizeof(buffer));

		if (count > 0) {
			if (out && out_size > 1) {
				size_t room = out_size - 1 - total;
				size_t copy = (size_t)count < room ?
					      (size_t)count : room;

				if (copy > 0) {
					memcpy(out + total, buffer, copy);
					total += copy;
					out[total] = '\0';
				}
			}
			continue;
		}
		if (count == 0)
			break;
		if (errno != EINTR)
			break;
	}
	close(pipefd[0]);
	for (;;) {
		if (waitpid(pid, &status, 0) >= 0)
			break;
		if (errno != EINTR)
			return -1;
	}
	if (WIFEXITED(status) && exit_code)
		*exit_code = WEXITSTATUS(status);
	return 0;
}

static int run_git_in(const char *repo, const char *const *args,
		      char *out, size_t out_size, int *exit_code)
{
	char *argv[64];
	int argc = 0;
	int index;

	argv[argc++] = git_binary;
	argv[argc++] = "-C";
	argv[argc++] = (char *)repo;
	for (index = 0; args[index] && argc < 63; index++)
		argv[argc++] = (char *)args[index];
	argv[argc] = NULL;
	return run_process(git_binary, argv, out, out_size, exit_code);
}

static int git_must(const char *repo, const char *const *args)
{
	char output[TEST_OUTPUT_SIZE];
	int exit_code = -1;

	if (run_git_in(repo, args, output, sizeof(output), &exit_code) != 0)
		return -1;
	CHECK(exit_code == 0, "git failed in %s: %s", repo, output);
	return 0;
}

static int run_bump_args(const char *repo, const char *const *args, char *out,
			 size_t out_size, int *exit_code)
{
	char *argv[16];
	int argc = 0;
	int index;

	setenv("BUILD_WORKSPACE_DIRECTORY", repo, 1);
	argv[argc++] = bump_binary;
	for (index = 0; args[index] && argc < 15; index++)
		argv[argc++] = (char *)args[index];
	argv[argc] = NULL;
	return run_process(bump_binary, argv, out, out_size, exit_code);
}

static int run_bump(const char *repo, const char *level, char *out,
		    size_t out_size, int *exit_code)
{
	const char *args[6];
	int index = 0;

	args[index++] = "--branch";
	args[index++] = "dev";
	args[index++] = "--message-prefix";
	args[index++] = "strimserver";
	args[index++] = level;
	args[index] = NULL;
	return run_bump_args(repo, args, out, out_size, exit_code);
}

struct fixture {
	char *root;
	char repo[BUMP_PATH_MAX];
	char origin[BUMP_PATH_MAX];
	char github[BUMP_PATH_MAX];
};

static void fixture_cleanup(struct fixture *fixture)
{
	if (!fixture)
		return;
	if (fixture->root) {
		remove_tree(fixture->root);
		free(fixture->root);
	}
	memset(fixture, 0, sizeof(*fixture));
}

static int init_fixture_branch(struct fixture *fixture, const char *branch)
{
	static const char *const name_args[] = { "config", "user.name",
						 "Bump Version Test", NULL };
	static const char *const email_args[] = { "config", "user.email",
						  "bump@example.com", NULL };
	static const char *const add_args[] = { "add", "file", NULL };
	static const char *const commit_args[] = { "commit", "-q", "-m",
						   "init", NULL };
	static const char *const tag_args[] = { "tag", "-a", "v1.2.3", "-m",
						"init", NULL };
	char file_path[BUMP_PATH_MAX];
	const char *args_buffer[8];

	memset(fixture, 0, sizeof(*fixture));
	fixture->root = make_temp_dir(temp_root, "fixture-");
	CHECK(fixture->root != NULL,
	      "cannot create fixture directory: %s", strerror(errno));
	CHECK(join_path(fixture->repo, sizeof(fixture->repo), fixture->root,
			"repo") == 0, "repo path too long");
	CHECK(join_path(fixture->origin, sizeof(fixture->origin), fixture->root,
			"origin.git") == 0, "origin path too long");
	CHECK(join_path(fixture->github, sizeof(fixture->github), fixture->root,
			"github.git") == 0, "github path too long");
	CHECK(mkdir(fixture->repo, 0700) == 0, "mkdir repo failed");
	CHECK(mkdir(fixture->origin, 0700) == 0, "mkdir origin failed");
	CHECK(mkdir(fixture->github, 0700) == 0, "mkdir github failed");
	args_buffer[0] = "init";
	args_buffer[1] = "-q";
	args_buffer[2] = "-b";
	args_buffer[3] = (char *)branch;
	args_buffer[4] = NULL;
	CHECK(git_must(fixture->repo, args_buffer) == 0, "init repo failed");
	args_buffer[0] = "init";
	args_buffer[1] = "-q";
	args_buffer[2] = "--bare";
	args_buffer[3] = "-b";
	args_buffer[4] = (char *)branch;
	args_buffer[5] = NULL;
	CHECK(git_must(fixture->origin, args_buffer) == 0, "init origin failed");
	CHECK(git_must(fixture->github, args_buffer) == 0, "init github failed");
	CHECK(git_must(fixture->repo, name_args) == 0, "set user.name failed");
	CHECK(git_must(fixture->repo, email_args) == 0, "set user.email failed");
	CHECK(join_path(file_path, sizeof(file_path), fixture->repo,
			"file") == 0, "file path too long");
	CHECK(write_file(file_path, "initial\n") == 0, "write file failed");
	CHECK(git_must(fixture->repo, add_args) == 0, "git add failed");
	CHECK(git_must(fixture->repo, commit_args) == 0, "git commit failed");

	args_buffer[0] = "remote";
	args_buffer[1] = "add";
	args_buffer[2] = "origin";
	args_buffer[3] = fixture->origin;
	args_buffer[4] = NULL;
	CHECK(git_must(fixture->repo, args_buffer) == 0,
	      "adding origin remote failed");
	args_buffer[0] = "remote";
	args_buffer[1] = "add";
	args_buffer[2] = "github";
	args_buffer[3] = fixture->github;
	args_buffer[4] = NULL;
	CHECK(git_must(fixture->repo, args_buffer) == 0,
	      "adding github remote failed");

	args_buffer[0] = "push";
	args_buffer[1] = "-q";
	args_buffer[2] = "origin";
	args_buffer[3] = (char *)branch;
	args_buffer[4] = NULL;
	CHECK(git_must(fixture->repo, args_buffer) == 0,
	      "pushing branch to origin failed");
	args_buffer[0] = "push";
	args_buffer[1] = "-q";
	args_buffer[2] = "github";
	args_buffer[3] = (char *)branch;
	args_buffer[4] = NULL;
	CHECK(git_must(fixture->repo, args_buffer) == 0,
	      "pushing branch to github failed");

	CHECK(git_must(fixture->repo, tag_args) == 0, "creating tag failed");
	args_buffer[0] = "push";
	args_buffer[1] = "-q";
	args_buffer[2] = "origin";
	args_buffer[3] = "v1.2.3";
	args_buffer[4] = NULL;
	CHECK(git_must(fixture->repo, args_buffer) == 0,
	      "pushing tag to origin failed");
	args_buffer[0] = "push";
	args_buffer[1] = "-q";
	args_buffer[2] = "github";
	args_buffer[3] = "v1.2.3";
	args_buffer[4] = NULL;
	CHECK(git_must(fixture->repo, args_buffer) == 0,
	      "pushing tag to github failed");
	return 0;
}

static int init_fixture(struct fixture *fixture)
{
	return init_fixture_branch(fixture, "dev");
}

static int output_contains(const char *output, const char *needle)
{
	return strstr(output, needle) != NULL;
}

static int verify_remote_tag(const struct fixture *fixture,
			     const char *remote_path,
			     const char *tag_name,
			     const char *expected_commit)
{
	char tag_ref[256];
	char peeled_ref[256];
	char output[TEST_OUTPUT_SIZE];
	const char *args_peel[4];
	const char *args_type[4];
	int exit_code;

	snprintf(tag_ref, sizeof(tag_ref), "refs/tags/%s", tag_name);
	snprintf(peeled_ref, sizeof(peeled_ref), "refs/tags/%s^{}", tag_name);
	args_peel[0] = "rev-parse";
	args_peel[1] = peeled_ref;
	args_peel[2] = NULL;
	if (run_git_in(remote_path, args_peel, output, sizeof(output),
		       &exit_code) != 0)
		return -1;
	CHECK(exit_code == 0, "remote %s missing tag %s: %s", remote_path,
	      tag_name, output);
	{
		size_t length = strlen(output);

		while (length > 0 && (output[length - 1] == '\n' ||
				      output[length - 1] == '\r'))
			output[--length] = '\0';
		CHECK(strcmp(output, expected_commit) == 0,
		      "remote %s tag %s points to %s, expected %s",
		      remote_path, tag_name, output, expected_commit);
	}
	args_type[0] = "cat-file";
	args_type[1] = "-t";
	args_type[2] = tag_ref;
	args_type[3] = NULL;
	if (run_git_in(remote_path, args_type, output, sizeof(output),
		       &exit_code) != 0)
		return -1;
	CHECK(exit_code == 0, "remote %s cat-file failed: %s", remote_path,
	      output);
	{
		size_t length = strlen(output);

		while (length > 0 && (output[length - 1] == '\n' ||
				      output[length - 1] == '\r'))
			output[--length] = '\0';
		while (length > 0 && (output[length - 1] == '\n' ||
				      output[length - 1] == '\r'))
			output[--length] = '\0';
		CHECK(strcmp(output, "tag") == 0,
		      "remote %s ref %s is %s, expected annotated tag",
		      remote_path, tag_ref, output);
	}
	(void)fixture;
	return 0;
}

static int get_head(const char *repo, char *out, size_t out_size)
{
	static const char *const args[] = { "rev-parse", "HEAD", NULL };
	int exit_code;

	if (run_git_in(repo, args, out, out_size, &exit_code) != 0)
		return -1;
	CHECK(exit_code == 0, "rev-parse HEAD failed in %s: %s", repo, out);
	{
		size_t length = strlen(out);

		while (length > 0 && (out[length - 1] == '\n' ||
				      out[length - 1] == '\r'))
			out[--length] = '\0';
	}
	return 0;
}

static int test_usage(void)
{
	char output[TEST_OUTPUT_SIZE];
	int exit_code = -1;

	CHECK(run_bump(temp_root, "foo", output, sizeof(output),
		       &exit_code) == 0, "running bump failed");
	CHECK(exit_code != 0, "invalid level unexpectedly succeeded");
	CHECK(output_contains(output, "usage:"),
	      "invalid level did not print usage: %s", output);
	return 0;
}

static int test_defaults(void)
{
	struct fixture fixture;
	char output[TEST_OUTPUT_SIZE];
	const char *args[] = { NULL };
	static const char *const message_args[] = {
		"cat-file", "-p", "refs/tags/v1.2.4", NULL
	};
	char message_output[TEST_OUTPUT_SIZE];
	int exit_code = -1;

	if (init_fixture_branch(&fixture, "main") != 0) {
		fixture_cleanup(&fixture);
		return -1;
	}
	CHECK(run_bump_args(fixture.repo, args, output, sizeof(output),
			    &exit_code) == 0, "run bump failed");
	CHECK(exit_code == 0, "default bump failed: %s", output);
	CHECK(output_contains(output, "bumping v1.2.3 -> v1.2.4 (patch)"),
	      "unexpected default bump output: %s", output);
	CHECK(output_contains(output, "pushed v1.2.4 to origin"),
	      "default origin push missing: %s", output);
	CHECK(output_contains(output, "pushed v1.2.4 to github"),
	      "default github push missing: %s", output);
	CHECK(run_git_in(fixture.repo, message_args, message_output,
			 sizeof(message_output), &exit_code) == 0 &&
		      exit_code == 0,
	      "reading default tag message failed: %s", message_output);
	CHECK(output_contains(message_output, "Release v1.2.4"),
	      "unexpected default tag message: %s", message_output);
	fixture_cleanup(&fixture);
	return 0;
}

static int test_happy_path_and_levels(void)
{
	struct fixture fixture;
	char output[TEST_OUTPUT_SIZE];
	char head[128];
	int exit_code = -1;
	static const char *const restore_args[] = { "checkout", "--", "file",
						    NULL };
	static const char *const feature_args[] = { "checkout", "-q", "-b",
						    "feature", NULL };
	static const char *const dev_args[] = { "checkout", "-q", "dev", NULL };

	if (init_fixture(&fixture) != 0) {
		fixture_cleanup(&fixture);
		return -1;
	}
	if (get_head(fixture.repo, head, sizeof(head)) != 0) {
		fixture_cleanup(&fixture);
		return -1;
	}

	{
		char file_path[BUMP_PATH_MAX];

		CHECK(join_path(file_path, sizeof(file_path), fixture.repo,
				"file") == 0, "path too long");
		CHECK(write_file(file_path, "dirty\n") == 0,
		      "cannot dirty worktree");
	}
	CHECK(run_bump(fixture.repo, "patch", output, sizeof(output),
		       &exit_code) == 0, "run bump failed");
	CHECK(exit_code != 0, "dirty worktree unexpectedly succeeded");
	CHECK(output_contains(output, "uncommitted changes"),
	      "dirty worktree error missing: %s", output);
	CHECK(git_must(fixture.repo, restore_args) == 0, "restore failed");

	CHECK(git_must(fixture.repo, feature_args) == 0,
	      "checkout feature failed");
	CHECK(run_bump(fixture.repo, "patch", output, sizeof(output),
		       &exit_code) == 0, "run bump failed");
	CHECK(exit_code != 0, "wrong branch unexpectedly succeeded");
	CHECK(output_contains(output, "must be on branch 'dev'"),
	      "wrong branch error missing: %s", output);
	CHECK(git_must(fixture.repo, dev_args) == 0, "checkout dev failed");

	CHECK(run_bump(fixture.repo, "patch", output, sizeof(output),
		       &exit_code) == 0, "run bump failed");
	CHECK(exit_code == 0, "patch bump failed: %s", output);
	CHECK(output_contains(output, "bumping v1.2.3 -> v1.2.4 (patch)"),
	      "unexpected patch output: %s", output);
	CHECK(output_contains(output, "pushed v1.2.4 to origin"),
	      "origin push missing: %s", output);
	CHECK(output_contains(output, "pushed v1.2.4 to github"),
	      "github push missing: %s", output);
	CHECK(verify_remote_tag(&fixture, fixture.origin, "v1.2.4", head) == 0,
	      "origin tag verification failed");
	CHECK(verify_remote_tag(&fixture, fixture.github, "v1.2.4", head) == 0,
	      "github tag verification failed");
	{
		static const char *const message_args[] = {
			"cat-file", "-p", "refs/tags/v1.2.4", NULL
		};
		char message_output[TEST_OUTPUT_SIZE];

		CHECK(run_git_in(fixture.repo, message_args, message_output,
				 sizeof(message_output), &exit_code) == 0 &&
			      exit_code == 0,
		      "reading tag message failed: %s", message_output);
		CHECK(output_contains(message_output,
				      "strimserver v1.2.4"),
		      "unexpected tag message: %s", message_output);
	}

	CHECK(run_bump(fixture.repo, "minor", output, sizeof(output),
		       &exit_code) == 0, "run bump failed");
	CHECK(exit_code == 0, "minor bump failed: %s", output);
	CHECK(output_contains(output, "bumping v1.2.4 -> v1.3.0 (minor)"),
	      "unexpected minor output: %s", output);
	CHECK(verify_remote_tag(&fixture, fixture.origin, "v1.3.0", head) == 0,
	      "origin minor tag verification failed");

	CHECK(run_bump(fixture.repo, "major", output, sizeof(output),
		       &exit_code) == 0, "run bump failed");
	CHECK(exit_code == 0, "major bump failed: %s", output);
	CHECK(output_contains(output, "bumping v1.3.0 -> v2.0.0 (major)"),
	      "unexpected major output: %s", output);
	CHECK(verify_remote_tag(&fixture, fixture.github, "v2.0.0", head) == 0,
	      "github major tag verification failed");

	fixture_cleanup(&fixture);
	return 0;
}

static int test_no_tags(void)
{
	struct fixture fixture;
	char output[TEST_OUTPUT_SIZE];
	int exit_code = -1;
	static const char *const tag_delete_args[] = { "tag", "-d", "v1.2.3",
						      NULL };

	if (init_fixture(&fixture) != 0) {
		fixture_cleanup(&fixture);
		return -1;
	}
	CHECK(git_must(fixture.repo, tag_delete_args) == 0,
	      "deleting tag failed");
	CHECK(run_bump(fixture.repo, "patch", output, sizeof(output),
		       &exit_code) == 0, "run bump failed");
	CHECK(exit_code != 0, "bump without tags unexpectedly succeeded");
	CHECK(output_contains(output, "no tag found"),
	      "missing no-tag error: %s", output);
	fixture_cleanup(&fixture);
	return 0;
}

static int test_tag_not_on_dev_line(void)
{
	struct fixture fixture;
	char output[TEST_OUTPUT_SIZE];
	int exit_code = -1;
	static const char *const side_args[] = { "checkout", "-q", "-b", "side",
						NULL };
	static const char *const dev_args[] = { "checkout", "-q", "dev", NULL };
	static const char *const add_args[] = { "add", "side", NULL };
	static const char *const commit_args[] = { "commit", "-q", "-m",
						   "side", NULL };
	static const char *const tag_args[] = { "tag", "-a", "v9.0.0", "-m",
						"side", NULL };

	if (init_fixture(&fixture) != 0) {
		fixture_cleanup(&fixture);
		return -1;
	}
	{
		char side_path[BUMP_PATH_MAX];

		CHECK(join_path(side_path, sizeof(side_path), fixture.repo,
				"side") == 0, "side path too long");
		CHECK(write_file(side_path, "side\n") == 0,
		      "writing side file failed");
	}
	CHECK(git_must(fixture.repo, side_args) == 0, "checkout side failed");
	CHECK(git_must(fixture.repo, add_args) == 0, "add side failed");
	CHECK(git_must(fixture.repo, commit_args) == 0, "commit side failed");
	CHECK(git_must(fixture.repo, tag_args) == 0, "tag side failed");
	CHECK(git_must(fixture.repo, dev_args) == 0, "checkout dev failed");
	CHECK(run_bump(fixture.repo, "patch", output, sizeof(output),
		       &exit_code) == 0, "run bump failed");
	CHECK(exit_code != 0, "tag off dev line unexpectedly succeeded");
	CHECK(output_contains(output, "not reachable from HEAD"),
	      "missing reachability error: %s", output);
	fixture_cleanup(&fixture);
	return 0;
}

static int test_remote_divergence(void)
{
	struct fixture fixture;
	char output[TEST_OUTPUT_SIZE];
	int exit_code = -1;
	static const char *const reset_args[] = { "reset", "-q", "--hard",
						  "HEAD~1", NULL };
	static const char *const commit_args[] = { "commit", "-q", "--allow-empty",
						   "-m", "second", NULL };
	static const char *const push_origin_args[] = { "push", "-q", "origin",
							"dev", NULL };

	if (init_fixture(&fixture) != 0) {
		fixture_cleanup(&fixture);
		return -1;
	}
	CHECK(git_must(fixture.repo, commit_args) == 0,
	      "creating second commit failed");
	CHECK(git_must(fixture.repo, push_origin_args) == 0,
	      "pushing divergent dev failed");
	CHECK(git_must(fixture.repo, reset_args) == 0, "reset failed");
	CHECK(run_bump(fixture.repo, "patch", output, sizeof(output),
		       &exit_code) == 0, "run bump failed");
	CHECK(exit_code != 0, "divergent remote unexpectedly succeeded");
	CHECK(output_contains(output, "branch 'dev' is at") &&
	      output_contains(output, "local HEAD is"),
	      "missing divergence error: %s", output);
	fixture_cleanup(&fixture);
	return 0;
}

static int test_partial_push_failure(void)
{
	struct fixture fixture;
	char output[TEST_OUTPUT_SIZE];
	char head[128];
	int exit_code = -1;
	const char *set_url_args[6];
	static const char *const tag_type_args[] = {
		"cat-file", "-t", "refs/tags/v1.2.4", NULL
	};
	char tag_type[TEST_OUTPUT_SIZE];

	if (init_fixture(&fixture) != 0) {
		fixture_cleanup(&fixture);
		return -1;
	}
	if (get_head(fixture.repo, head, sizeof(head)) != 0) {
		fixture_cleanup(&fixture);
		return -1;
	}
	set_url_args[0] = "remote";
	set_url_args[1] = "set-url";
	set_url_args[2] = "--push";
	set_url_args[3] = "github";
	set_url_args[4] = fixture.root;
	set_url_args[5] = NULL;
	CHECK(git_must(fixture.repo, set_url_args) == 0,
	      "setting bad github push URL failed");
	CHECK(run_bump(fixture.repo, "patch", output, sizeof(output),
		       &exit_code) == 0, "run bump failed");
	CHECK(exit_code != 0, "partial push failure unexpectedly succeeded");
	CHECK(output_contains(output, "failed to push to 1 remote(s)"),
	      "missing partial failure report: %s", output);
	CHECK(verify_remote_tag(&fixture, fixture.origin, "v1.2.4", head) == 0,
	      "origin tag missing after github push failure");
	CHECK(run_git_in(fixture.repo, tag_type_args, tag_type,
			 sizeof(tag_type), &exit_code) == 0 &&
		      exit_code == 0,
	      "local tag missing after push failure: %s", tag_type);
	{
		size_t length = strlen(tag_type);

		while (length > 0 && (tag_type[length - 1] == '\n' ||
				      tag_type[length - 1] == '\r'))
			tag_type[--length] = '\0';
		CHECK(strcmp(tag_type, "tag") == 0,
		      "local tag is not annotated: %s", tag_type);
	}
	fixture_cleanup(&fixture);
	return 0;
}

static char *resolve_runfile(const char *env_name, const char *suffix)
{
	const char *rlocation = getenv(env_name);
	const char *srcdir = getenv("TEST_SRCDIR");
	const char *workspace = getenv("TEST_WORKSPACE");

	if (rlocation && *rlocation) {
		if (rlocation[0] == '/' && access(rlocation, X_OK) == 0)
			return strdup(rlocation);
		if (srcdir && *srcdir) {
			size_t size = strlen(srcdir) + strlen(rlocation) + 2;
			char *candidate = malloc(size);

			if (!candidate)
				return NULL;
			snprintf(candidate, size, "%s/%s", srcdir, rlocation);
			if (access(candidate, X_OK) == 0)
				return candidate;
			free(candidate);
		}
		if (access(rlocation, X_OK) == 0)
			return strdup(rlocation);
	}
	if (srcdir && workspace && *srcdir && *workspace && suffix) {
		size_t size = strlen(srcdir) + strlen(workspace) + strlen(suffix)
			      + 2;
		char *candidate = malloc(size);

		if (!candidate)
			return NULL;
		snprintf(candidate, size, "%s/%s/%s", srcdir, workspace,
			 suffix);
		if (access(candidate, X_OK) == 0)
			return candidate;
		free(candidate);
	}
	return NULL;
}

static int prepare_environment(void)
{
	char bin_path[BUMP_PATH_MAX];
	char link_path[BUMP_PATH_MAX];
	char path_value[BUMP_PATH_MAX * 2];

	bump_binary = resolve_runfile("BUMP_VERSION_RLOCATION",
				      "core/bump_version");
	CHECK(bump_binary != NULL, "cannot resolve bump_version runfile");
	git_binary = resolve_runfile("GIT_RLOCATION", "third_party/git/git");
	CHECK(git_binary != NULL, "cannot resolve git runfile");
	original_path = getenv("PATH") ? strdup(getenv("PATH")) : strdup("");
	CHECK(original_path != NULL, "out of memory");
	temp_root = make_temp_dir("/tmp", "bump-version-test-");
	CHECK(temp_root != NULL, "cannot create temp root");

	CHECK(setenv("HOME", temp_root, 1) == 0, "setenv HOME failed");
	{
		char template_dir[BUMP_PATH_MAX];

		CHECK(join_path(template_dir, sizeof(template_dir), temp_root,
				"templates") == 0, "template path too long");
		CHECK(mkdir(template_dir, 0700) == 0,
		      "mkdir template dir failed");
		CHECK(setenv("GIT_TEMPLATE_DIR", template_dir, 1) == 0,
		      "setenv GIT_TEMPLATE_DIR failed");
	}
	CHECK(setenv("GIT_CONFIG_GLOBAL", "/dev/null", 1) == 0,
	      "setenv GIT_CONFIG_GLOBAL failed");
	CHECK(setenv("GIT_CONFIG_NOSYSTEM", "1", 1) == 0,
	      "setenv GIT_CONFIG_NOSYSTEM failed");
	CHECK(setenv("GIT_TERMINAL_PROMPT", "0", 1) == 0,
	      "setenv GIT_TERMINAL_PROMPT failed");
	CHECK(unsetenv("GIT_DIR") == 0 && unsetenv("GIT_WORK_TREE") == 0,
	      "unsetenv GIT_DIR failed");
	CHECK(join_path(bin_path, sizeof(bin_path), temp_root, "bin") == 0,
	      "bin path too long");
	CHECK(mkdir(bin_path, 0700) == 0, "mkdir bin failed");
	CHECK(join_path(link_path, sizeof(link_path), bin_path,
			"git-receive-pack") == 0, "link path too long");
	CHECK(symlink(git_binary, link_path) == 0, "symlink receive-pack failed");
	CHECK(join_path(link_path, sizeof(link_path), bin_path,
			"git-upload-pack") == 0, "link path too long");
	CHECK(symlink(git_binary, link_path) == 0, "symlink upload-pack failed");
	CHECK(join_path(link_path, sizeof(link_path), bin_path, "git") == 0,
	      "link path too long");
	CHECK(symlink(git_binary, link_path) == 0, "symlink git failed");
	CHECK(snprintf(path_value, sizeof(path_value), "%s:%s", bin_path,
		       original_path) < (int)sizeof(path_value),
	      "PATH too long");
	CHECK(setenv("PATH", path_value, 1) == 0, "setenv PATH failed");
	return 0;
}

static void cleanup_environment(void)
{
	if (temp_root) {
		remove_tree(temp_root);
		free(temp_root);
		temp_root = NULL;
	}
	free(bump_binary);
	free(git_binary);
	free(original_path);
}

int main(void)
{
	int failures = 0;

	if (prepare_environment() != 0) {
		cleanup_environment();
		return 1;
	}
	if (test_usage() != 0)
		failures++;
	if (test_defaults() != 0)
		failures++;
	if (test_happy_path_and_levels() != 0)
		failures++;
	if (test_no_tags() != 0)
		failures++;
	if (test_tag_not_on_dev_line() != 0)
		failures++;
	if (test_remote_divergence() != 0)
		failures++;
	if (test_partial_push_failure() != 0)
		failures++;
	cleanup_environment();
	return failures == 0 ? 0 : 1;
}
