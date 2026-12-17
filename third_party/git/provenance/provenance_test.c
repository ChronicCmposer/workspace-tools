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

#include "provenance.h"

static char *git_binary;
static char *fake_ssh_binary;

#define CHECK(cond, ...) do { \
	if (!(cond)) { \
		fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
		fprintf(stderr, __VA_ARGS__); \
		fprintf(stderr, "\n"); \
		return -1; \
	} \
} while (0)

static int contains(const char *text, const char *needle)
{
	return strstr(text, needle) != NULL;
}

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
				char child[PATH_MAX];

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

static char *make_temp_root(void)
{
	const char *tmp = getenv("TMPDIR");
	size_t size;
	char *root;

	if (!tmp || !*tmp)
		tmp = "/tmp";
	size = strlen(tmp) + 64;
	root = malloc(size);
	if (!root)
		return NULL;
	snprintf(root, size, "%s/provenance-test-XXXXXX", tmp);
	if (!mkdtemp(root)) {
		free(root);
		return NULL;
	}
	return root;
}

static int build_git_args(const char *repo, va_list args, char **argv,
			  int max_args)
{
	int argc = 0;

	if (max_args < 4)
		return -1;
	argv[argc++] = (char *)git_binary;
	argv[argc++] = (char *)"-C";
	argv[argc++] = (char *)repo;
	while (argc < max_args - 1) {
		const char *arg = va_arg(args, const char *);

		if (!arg)
			break;
		argv[argc++] = (char *)arg;
	}
	argv[argc] = NULL;
	return argc;
}

static int wait_for_child(pid_t pid)
{
	int status;

	if (waitpid(pid, &status, 0) < 0)
		return -1;
	if (WIFEXITED(status))
		return WEXITSTATUS(status);
	return -1;
}

static int run_git(const char *repo, ...)
{
	char *argv[64];
	va_list args;
	pid_t pid;

	va_start(args, repo);
	build_git_args(repo, args, argv, 64);
	va_end(args);

	pid = fork();
	if (pid < 0)
		return -1;
	if (pid == 0) {
		int devnull = open("/dev/null", O_WRONLY);

		if (devnull >= 0) {
			dup2(devnull, STDOUT_FILENO);
			dup2(devnull, STDERR_FILENO);
			close(devnull);
		}
		execv(git_binary, argv);
		_exit(127);
	}
	return wait_for_child(pid);
}

static int run_git_capture(const char *repo, char *out, size_t out_size, ...)
{
	char *argv[64];
	va_list args;
	int pipefd[2];
	pid_t pid;
	size_t total = 0;

	if (!out || out_size == 0)
		return -1;
	out[0] = '\0';

	va_start(args, out_size);
	build_git_args(repo, args, argv, 64);
	va_end(args);

	if (pipe(pipefd) < 0)
		return -1;
	pid = fork();
	if (pid < 0) {
		close(pipefd[0]);
		close(pipefd[1]);
		return -1;
	}
	if (pid == 0) {
		int devnull = open("/dev/null", O_WRONLY);

		close(pipefd[0]);
		dup2(pipefd[1], STDOUT_FILENO);
		close(pipefd[1]);
		if (devnull >= 0) {
			dup2(devnull, STDERR_FILENO);
			close(devnull);
		}
		execv(git_binary, argv);
		_exit(127);
	}

	close(pipefd[1]);
	while (total + 1 < out_size) {
		ssize_t count = read(pipefd[0], out + total,
				     out_size - 1 - total);
		if (count <= 0)
			break;
		total += (size_t)count;
	}
	if (total + 1 >= out_size) {
		char drain[256];

		while (read(pipefd[0], drain, sizeof(drain)) > 0)
			;
	}
	close(pipefd[0]);
	out[total] = '\0';
	while (total > 0 && (out[total - 1] == '\n' || out[total - 1] == '\r'))
		out[--total] = '\0';
	return wait_for_child(pid);
}

static int create_repo(const char *path)
{
	CHECK(mkdir(path, 0700) == 0, "mkdir(%s): %s", path, strerror(errno));
	CHECK(run_git(path, "init", "-b", "main", NULL) == 0,
	      "git init failed in %s", path);
	CHECK(run_git(path, "config", "user.name", "Provenance Test", NULL) == 0,
	      "setting user.name failed");
	CHECK(run_git(path, "config", "user.email",
		      "provenance@example.com", NULL) == 0,
	      "setting user.email failed");
	return 0;
}

static int commit_file(const char *repo, const char *relative,
		       const char *content, const char *message)
{
	char path[PATH_MAX];

	CHECK(join_path(path, sizeof(path), repo, relative) == 0,
	      "path too long");
	CHECK(write_file(path, content) == 0, "writing %s failed", path);
	CHECK(run_git(repo, "add", "--", relative, NULL) == 0,
	      "git add %s failed", relative);
	CHECK(run_git(repo, "commit", "-m", message, NULL) == 0,
	      "git commit failed in %s", repo);
	return 0;
}

static int tag_annotated(const char *repo, const char *name)
{
	CHECK(run_git(repo, "tag", "-a", "-m", "release", name, NULL) == 0,
	      "annotated tag %s failed", name);
	return 0;
}

static int tag_lightweight(const char *repo, const char *name)
{
	CHECK(run_git(repo, "tag", name, NULL) == 0,
	      "lightweight tag %s failed", name);
	return 0;
}

static int tag_annotated_message(const char *repo, const char *name,
				 const char *message)
{
	CHECK(run_git(repo, "tag", "-a", "-m", message, name, NULL) == 0,
	      "annotated tag %s failed", name);
	return 0;
}

static int make_bare_remote(const char *path)
{
	CHECK(mkdir(path, 0700) == 0, "mkdir(%s): %s", path, strerror(errno));
	CHECK(run_git(path, "init", "--bare", "-b", "main", NULL) == 0,
	      "git init --bare failed in %s", path);
	return 0;
}

static int ssh_url_for_path(char *out, size_t out_size, const char *path)
{
	int written = snprintf(out, out_size,
			       "ssh://git@example.invalid%s", path);

	return written >= 0 && (size_t)written < out_size ? 0 : -1;
}

static int add_ssh_remote(const char *repo, const char *remote_name,
			  const char *bare_path)
{
	char url[PATH_MAX];

	CHECK(ssh_url_for_path(url, sizeof(url), bare_path) == 0,
	      "SSH URL too long for %s", bare_path);
	CHECK(run_git(repo, "remote", "add", remote_name, url, NULL) == 0,
	      "git remote add %s failed", remote_name);
	return 0;
}

static int push_remote_refs(const char *repo, const char *remote_name,
			    const char *tag, int push_main, int push_tag)
{
	char tag_refspec[PATH_MAX];

	if (push_tag && tag) {
		int written = snprintf(tag_refspec, sizeof(tag_refspec),
				       "refs/tags/%s:refs/tags/%s", tag, tag);

		CHECK(written >= 0 && (size_t)written < sizeof(tag_refspec),
		      "tag refspec too long");
	}

	if (push_main && push_tag && tag)
		CHECK(run_git(repo, "push", remote_name,
			      "refs/heads/main:refs/heads/main", tag_refspec,
			      NULL) == 0,
		      "git push %s (main+tag) failed", remote_name);
	else if (push_main)
		CHECK(run_git(repo, "push", remote_name,
			      "refs/heads/main:refs/heads/main", NULL) == 0,
		      "git push %s (main) failed", remote_name);
	else if (push_tag && tag)
		CHECK(run_git(repo, "push", remote_name, tag_refspec, NULL) == 0,
		      "git push %s (tag) failed", remote_name);
	return 0;
}

static int sync_remote(const char *repo, const char *root,
		       const char *bare_basename, const char *remote_name,
		       const char *tag, int push_main, int push_tag)
{
	char bare_path[PATH_MAX];

	CHECK(join_path(bare_path, sizeof(bare_path), root,
			bare_basename) == 0,
	      "path too long");
	CHECK(make_bare_remote(bare_path) == 0, "creating bare remote failed");
	CHECK(add_ssh_remote(repo, remote_name, bare_path) == 0,
	      "adding remote %s failed", remote_name);
	CHECK(push_remote_refs(repo, remote_name, tag, push_main, push_tag) ==
		      0,
	      "syncing remote %s failed", remote_name);
	return 0;
}

static int sync_ready_remotes(const char *repo, const char *root,
			      const char *prefix, const char *tag)
{
	char origin_bare[PATH_MAX];
	char github_bare[PATH_MAX];

	CHECK(snprintf(origin_bare, sizeof(origin_bare), "%s-origin.git",
		       prefix) < (int)sizeof(origin_bare),
	      "origin bare name too long");
	CHECK(snprintf(github_bare, sizeof(github_bare), "%s-github.git",
		       prefix) < (int)sizeof(github_bare),
	      "github bare name too long");
	CHECK(sync_remote(repo, root, origin_bare, "origin", tag, 1, 1) == 0,
	      "syncing origin failed");
	CHECK(sync_remote(repo, root, github_bare, "github", tag, 1, 1) == 0,
	      "syncing github failed");
	return 0;
}

static int get_head(const char *repo, char *out, size_t out_size)
{
	CHECK(run_git_capture(repo, out, out_size, "rev-parse", "HEAD", NULL) == 0,
	      "git rev-parse HEAD failed");
	return 0;
}

static int is_lower_hex_40(const char *text)
{
	size_t i;

	if (strlen(text) != 40)
		return 0;
	for (i = 0; i < 40; i++) {
		char ch = text[i];

		if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f')))
			return 0;
	}
	return 1;
}

static int create_clean_tagged_repo(const char *repo, const char *tag)
{
	CHECK(create_repo(repo) == 0, "create_repo failed");
	CHECK(commit_file(repo, "file.txt", "hello\n", "initial") == 0,
	      "commit_file failed");
	CHECK(tag_annotated(repo, tag) == 0, "tag_annotated failed");
	return 0;
}

static int test_success(const char *root)
{
	char repo1[PATH_MAX], repo2[PATH_MAX];
	char err[1024], out[256], expected1[128], expected2[128];

	CHECK(join_path(repo1, sizeof(repo1), root, "repo1") == 0,
	      "path too long");
	CHECK(join_path(repo2, sizeof(repo2), root, "repo2") == 0,
	      "path too long");
	CHECK(create_clean_tagged_repo(repo1, "v1.0.0") == 0,
	      "creating repo1 failed");
	CHECK(sync_ready_remotes(repo1, root, "repo1", "v1.0.0") == 0,
	      "syncing repo1 remotes failed");
	CHECK(create_repo(repo2) == 0, "creating repo2 failed");
	CHECK(commit_file(repo2, "other.txt", "other\n", "initial") == 0,
	      "commit repo2 failed");
	CHECK(tag_annotated(repo2, "v2.0.0") == 0, "tag repo2 failed");
	CHECK(sync_ready_remotes(repo2, root, "repo2", "v2.0.0") == 0,
	      "syncing repo2 remotes failed");
	CHECK(get_head(repo1, expected1, sizeof(expected1)) == 0,
	      "get head repo1 failed");
	CHECK(get_head(repo2, expected2, sizeof(expected2)) == 0,
	      "get head repo2 failed");

	out[0] = 'x';
	CHECK(harness_git_stable_commit(out, sizeof(out)) == -1,
	      "commit getter before init must fail");
	CHECK(out[0] == '\0', "commit getter must clear output");
	out[0] = 'x';
	CHECK(harness_git_stable_tag(out, sizeof(out)) == -1,
	      "tag getter before init must fail");
	CHECK(out[0] == '\0', "tag getter must clear output");
	CHECK(harness_git_preflight(err, sizeof(err)) == -1,
	      "preflight before init must fail");
	CHECK(contains(err, "not initialized"),
	      "preflight error should mention initialization: %s", err);

	CHECK(harness_git_init(repo1, NULL, err, sizeof(err)) == 0,
	      "init repo1 failed: %s", err);
	out[0] = 'x';
	CHECK(harness_git_stable_commit(out, sizeof(out)) == -1,
	      "commit getter before preflight must fail");
	CHECK(out[0] == '\0', "commit getter output must be empty");
	out[0] = 'x';
	CHECK(harness_git_stable_tag(out, sizeof(out)) == -1,
	      "tag getter before preflight must fail");
	CHECK(out[0] == '\0', "tag getter output must be empty");

	CHECK(harness_git_preflight(err, sizeof(err)) == 0,
	      "preflight repo1 failed: %s", err);
	CHECK(err[0] == '\0', "successful preflight should clear error");
	CHECK(harness_git_stable_commit(out, sizeof(out)) == 0,
	      "commit getter failed");
	CHECK(is_lower_hex_40(out), "commit is not 40 lowercase hex: '%s'", out);
	CHECK(strcmp(out, expected1) == 0,
	      "commit mismatch: got '%s', expected '%s'", out, expected1);
	CHECK(harness_git_stable_tag(out, sizeof(out)) == 0,
	      "tag getter failed");
	CHECK(strcmp(out, "v1.0.0") == 0, "tag mismatch: got '%s'", out);

	harness_git_deinit();
	harness_git_deinit();
	out[0] = 'x';
	CHECK(harness_git_stable_commit(out, sizeof(out)) == -1,
	      "commit getter after deinit must fail");
	CHECK(out[0] == '\0', "commit getter after deinit must clear output");

	CHECK(harness_git_init(repo2, NULL, err, sizeof(err)) == 0,
	      "re-init repo2 failed: %s", err);
	CHECK(harness_git_preflight(err, sizeof(err)) == 0,
	      "preflight repo2 failed: %s", err);
	CHECK(harness_git_stable_commit(out, sizeof(out)) == 0,
	      "commit getter repo2 failed");
	CHECK(strcmp(out, expected2) == 0,
	      "repo2 commit mismatch: got '%s', expected '%s'", out, expected2);
	CHECK(harness_git_stable_tag(out, sizeof(out)) == 0,
	      "tag getter repo2 failed");
	CHECK(strcmp(out, "v2.0.0") == 0, "repo2 tag mismatch: got '%s'", out);
	harness_git_deinit();
	return 0;
}

static int test_dirty_tracked(const char *root)
{
	char repo1[PATH_MAX], repo2[PATH_MAX];
	char path[PATH_MAX], err[1024], out[256];

	CHECK(join_path(repo1, sizeof(repo1), root, "repo1") == 0,
	      "path too long");
	CHECK(join_path(repo2, sizeof(repo2), root, "repo2") == 0,
	      "path too long");
	CHECK(create_clean_tagged_repo(repo1, "v1.0.0") == 0,
	      "creating repo1 failed");
	CHECK(sync_ready_remotes(repo1, root, "dirty1", "v1.0.0") == 0,
	      "syncing dirty1 remotes failed");
	CHECK(join_path(path, sizeof(path), repo1, "file.txt") == 0,
	      "path too long");
	CHECK(write_file(path, "modified unstaged\n") == 0,
	      "writing modification failed");
	CHECK(harness_git_init(repo1, NULL, err, sizeof(err)) == 0,
	      "init repo1 failed: %s", err);
	CHECK(harness_git_preflight(err, sizeof(err)) == -1,
	      "dirty preflight must fail");
	CHECK(contains(err, "working tree is not clean"),
	      "missing cleanliness error: %s", err);
	CHECK(contains(err, "1 tracked change(s)"),
	      "missing tracked change count: %s", err);
	out[0] = 'x';
	CHECK(harness_git_stable_commit(out, sizeof(out)) == -1,
	      "getter must fail after failed preflight");
	CHECK(out[0] == '\0', "getter output must be empty");
	out[0] = 'x';
	CHECK(harness_git_stable_tag(out, sizeof(out)) == -1,
	      "tag getter must fail after failed preflight");
	CHECK(out[0] == '\0', "tag getter output must be empty");
	harness_git_deinit();

	CHECK(create_clean_tagged_repo(repo2, "v1.0.0") == 0,
	      "creating repo2 failed");
	CHECK(sync_ready_remotes(repo2, root, "dirty2", "v1.0.0") == 0,
	      "syncing dirty2 remotes failed");
	CHECK(join_path(path, sizeof(path), repo2, "file.txt") == 0,
	      "path too long");
	CHECK(write_file(path, "staged change\n") == 0,
	      "writing staged change failed");
	CHECK(run_git(repo2, "add", "--", "file.txt", NULL) == 0,
	      "git add failed");
	CHECK(harness_git_init(repo2, NULL, err, sizeof(err)) == 0,
	      "init repo2 failed: %s", err);
	CHECK(harness_git_preflight(err, sizeof(err)) == -1,
	      "staged preflight must fail");
	CHECK(contains(err, "working tree is not clean"),
	      "missing cleanliness error: %s", err);
	CHECK(contains(err, "1 tracked change(s)"),
	      "missing tracked change count: %s", err);
	out[0] = 'x';
	CHECK(harness_git_stable_commit(out, sizeof(out)) == -1,
	      "getter must fail after staged preflight failure");
	CHECK(out[0] == '\0', "getter output must be empty");
	harness_git_deinit();
	return 0;
}

static int test_untracked_and_ignored(const char *root)
{
	char repo1[PATH_MAX], repo2[PATH_MAX];
	char path[PATH_MAX], err[1024], out[256];

	CHECK(join_path(repo1, sizeof(repo1), root, "repo1") == 0,
	      "path too long");
	CHECK(join_path(repo2, sizeof(repo2), root, "repo2") == 0,
	      "path too long");

	CHECK(create_repo(repo1) == 0, "create repo1 failed");
	CHECK(commit_file(repo1, ".gitignore", "ignored.txt\n", "initial") == 0,
	      "commit .gitignore failed");
	CHECK(tag_annotated(repo1, "v1.0.0") == 0, "tag repo1 failed");
	CHECK(sync_ready_remotes(repo1, root, "ignored1", "v1.0.0") == 0,
	      "syncing ignored1 remotes failed");
	CHECK(join_path(path, sizeof(path), repo1, "ignored.txt") == 0,
	      "path too long");
	CHECK(write_file(path, "ignored content\n") == 0,
	      "writing ignored file failed");
	CHECK(harness_git_init(repo1, NULL, err, sizeof(err)) == 0,
	      "init repo1 failed: %s", err);
	CHECK(harness_git_preflight(err, sizeof(err)) == 0,
	      "ignored file must not fail preflight: %s", err);
	CHECK(harness_git_stable_tag(out, sizeof(out)) == 0 &&
	      strcmp(out, "v1.0.0") == 0, "tag getter failed after ignored file");
	harness_git_deinit();

	CHECK(create_clean_tagged_repo(repo2, "v1.0.0") == 0,
	      "create repo2 failed");
	CHECK(sync_ready_remotes(repo2, root, "ignored2", "v1.0.0") == 0,
	      "syncing ignored2 remotes failed");
	CHECK(join_path(path, sizeof(path), repo2, "untracked.txt") == 0,
	      "path too long");
	CHECK(write_file(path, "untracked\n") == 0,
	      "writing untracked file failed");
	CHECK(harness_git_init(repo2, NULL, err, sizeof(err)) == 0,
	      "init repo2 failed: %s", err);
	CHECK(harness_git_preflight(err, sizeof(err)) == -1,
	      "untracked file preflight must fail");
	CHECK(contains(err, "working tree is not clean"),
	      "missing cleanliness error: %s", err);
	CHECK(contains(err, "0 tracked change(s), 1 untracked file(s)"),
	      "missing untracked count: %s", err);
	harness_git_deinit();
	return 0;
}

static int test_branch_failures(const char *root)
{
	char repo1[PATH_MAX], repo2[PATH_MAX], err[1024];

	CHECK(join_path(repo1, sizeof(repo1), root, "detached") == 0,
	      "path too long");
	CHECK(join_path(repo2, sizeof(repo2), root, "devbranch") == 0,
	      "path too long");
	CHECK(create_clean_tagged_repo(repo1, "v1.0.0") == 0,
	      "create detached repo failed");
	CHECK(sync_ready_remotes(repo1, root, "detached", "v1.0.0") == 0,
	      "syncing detached remotes failed");
	CHECK(run_git(repo1, "checkout", "--detach", "HEAD", NULL) == 0,
	      "detach checkout failed");
	CHECK(harness_git_init(repo1, NULL, err, sizeof(err)) == 0,
	      "init detached repo failed: %s", err);
	CHECK(harness_git_preflight(err, sizeof(err)) == -1,
	      "detached preflight must fail");
	CHECK(contains(err, "HEAD is detached"),
	      "missing detached error: %s", err);
	CHECK(contains(err, "expected branch 'main'"),
	      "missing expected branch: %s", err);
	harness_git_deinit();

	CHECK(create_clean_tagged_repo(repo2, "v1.0.0") == 0,
	      "create dev repo failed");
	CHECK(sync_ready_remotes(repo2, root, "devbranch", "v1.0.0") == 0,
	      "syncing devbranch remotes failed");
	CHECK(run_git(repo2, "checkout", "-b", "dev", NULL) == 0,
	      "checkout -b dev failed");
	CHECK(harness_git_init(repo2, NULL, err, sizeof(err)) == 0,
	      "init dev repo failed: %s", err);
	CHECK(harness_git_preflight(err, sizeof(err)) == -1,
	      "dev branch preflight must fail");
	CHECK(contains(err, "current branch is 'dev'"),
	      "missing actual branch name: %s", err);
	CHECK(contains(err, "expected 'main'"),
	      "missing expected branch name: %s", err);
	harness_git_deinit();
	return 0;
}

static int test_tag_failures(const char *root)
{
	char repo[PATH_MAX], err[1024];

	CHECK(join_path(repo, sizeof(repo), root, "notags") == 0,
	      "path too long");
	CHECK(create_repo(repo) == 0, "create no-tag repo failed");
	CHECK(commit_file(repo, "file.txt", "hello\n", "initial") == 0,
	      "commit failed");
	CHECK(sync_remote(repo, root, "notags-origin.git", "origin", NULL, 1,
			  0) == 0,
	      "syncing notags remote failed");
	CHECK(harness_git_init(repo, NULL, err, sizeof(err)) == 0,
	      "init no-tag repo failed: %s", err);
	CHECK(harness_git_preflight(err, sizeof(err)) == -1,
	      "no-tag preflight must fail");
	CHECK(contains(err, "no tag points at HEAD"),
	      "missing no-tag error: %s", err);
	harness_git_deinit();

	CHECK(join_path(repo, sizeof(repo), root, "lightweight") == 0,
	      "path too long");
	CHECK(create_repo(repo) == 0, "create lightweight repo failed");
	CHECK(commit_file(repo, "file.txt", "hello\n", "initial") == 0,
	      "commit failed");
	CHECK(tag_lightweight(repo, "light") == 0, "lightweight tag failed");
	CHECK(sync_remote(repo, root, "lightweight-origin.git", "origin", NULL,
			  1, 0) == 0,
	      "syncing lightweight remote failed");
	CHECK(harness_git_init(repo, NULL, err, sizeof(err)) == 0,
	      "init lightweight repo failed: %s", err);
	CHECK(harness_git_preflight(err, sizeof(err)) == -1,
	      "lightweight preflight must fail");
	CHECK(contains(err, "lightweight tag"),
	      "missing lightweight error: %s", err);
	CHECK(contains(err, "light"), "missing lightweight tag name: %s", err);
	harness_git_deinit();

	CHECK(join_path(repo, sizeof(repo), root, "twotags") == 0,
	      "path too long");
	CHECK(create_repo(repo) == 0, "create two-tag repo failed");
	CHECK(commit_file(repo, "file.txt", "hello\n", "initial") == 0,
	      "commit failed");
	CHECK(tag_annotated(repo, "v1.0.0") == 0, "annotated tag failed");
	CHECK(tag_lightweight(repo, "l1") == 0, "lightweight tag failed");
	CHECK(sync_remote(repo, root, "twotags-origin.git", "origin", NULL, 1,
			  0) == 0,
	      "syncing twotags remote failed");
	CHECK(harness_git_init(repo, NULL, err, sizeof(err)) == 0,
	      "init two-tag repo failed: %s", err);
	CHECK(harness_git_preflight(err, sizeof(err)) == -1,
	      "two-tag preflight must fail");
	CHECK(contains(err, "multiple tags point at HEAD"),
	      "missing multiple-tag error: %s", err);
	CHECK(contains(err, "v1.0.0") && contains(err, "l1"),
	      "missing offending tag names: %s", err);
	harness_git_deinit();

	CHECK(join_path(repo, sizeof(repo), root, "nonversion") == 0,
	      "path too long");
	CHECK(create_repo(repo) == 0, "create nonversion repo failed");
	CHECK(commit_file(repo, "file.txt", "hello\n", "initial") == 0,
	      "commit failed");
	CHECK(tag_annotated(repo, "release-1") == 0,
	      "non-version tag failed");
	CHECK(sync_remote(repo, root, "nonversion-origin.git", "origin", NULL,
			  1, 0) == 0,
	      "syncing nonversion remote failed");
	CHECK(harness_git_init(repo, NULL, err, sizeof(err)) == 0,
	      "init nonversion repo failed: %s", err);
	CHECK(harness_git_preflight(err, sizeof(err)) == -1,
	      "non-version tag preflight must fail");
	CHECK(contains(err, "not a vX.Y.Z release tag"),
	      "missing non-version tag error: %s", err);
	CHECK(contains(err, "release-1"),
	      "missing non-version tag name: %s", err);
	harness_git_deinit();
	return 0;
}

static int test_multi_failure(const char *root)
{
	char repo[PATH_MAX], path[PATH_MAX], err[1024];

	CHECK(join_path(repo, sizeof(repo), root, "multi") == 0,
	      "path too long");
	CHECK(create_repo(repo) == 0, "create multi repo failed");
	CHECK(commit_file(repo, "file.txt", "hello\n", "initial") == 0,
	      "commit failed");
	CHECK(sync_remote(repo, root, "multi-origin.git", "origin", NULL, 1,
			  0) == 0,
	      "syncing multi remote failed");
	CHECK(run_git(repo, "checkout", "-b", "dev", NULL) == 0,
	      "checkout -b dev failed");
	CHECK(join_path(path, sizeof(path), repo, "untracked.txt") == 0,
	      "path too long");
	CHECK(write_file(path, "untracked\n") == 0,
	      "writing untracked file failed");
	CHECK(harness_git_init(repo, NULL, err, sizeof(err)) == 0,
	      "init multi repo failed: %s", err);
	CHECK(harness_git_preflight(err, sizeof(err)) == -1,
	      "multi-failure preflight must fail");
	CHECK(contains(err, "current branch is 'dev'"),
	      "missing branch failure: %s", err);
	CHECK(contains(err, "working tree is not clean"),
	      "missing worktree failure: %s", err);
	CHECK(contains(err, "0 tracked change(s), 1 untracked file(s)"),
	      "missing untracked count: %s", err);
	CHECK(contains(err, "no tag points at HEAD"),
	      "missing tag failure: %s", err);
	harness_git_deinit();
	return 0;
}

static int test_lifecycle_errors(const char *root)
{
	char repo[PATH_MAX], repo_no_tag[PATH_MAX], missing[PATH_MAX];
	char err[1024], out[256], tiny[6], small[5];
	int i;

	CHECK(join_path(repo, sizeof(repo), root, "repo") == 0,
	      "path too long");
	CHECK(join_path(repo_no_tag, sizeof(repo_no_tag), root, "no-tag") == 0,
	      "path too long");
	CHECK(join_path(missing, sizeof(missing), root, "does-not-exist") == 0,
	      "path too long");

	CHECK(harness_git_preflight(err, sizeof(err)) == -1,
	      "preflight before init must fail");
	CHECK(err[0] != '\0', "preflight before init must describe error");

	out[0] = 'x';
	CHECK(harness_git_stable_commit(out, sizeof(out)) == -1,
	      "commit getter before init must fail");
	CHECK(out[0] == '\0', "commit getter output must be empty");
	CHECK(harness_git_stable_tag(out, sizeof(out)) == -1,
	      "tag getter before init must fail");

	CHECK(harness_git_init(missing, NULL, err, sizeof(err)) == -1,
	      "init nonexistent path must fail");
	CHECK(err[0] != '\0', "init failure must describe error");
	CHECK(contains(err, "cannot change") || contains(err, "not a git repository"),
	      "unexpected init error: %s", err);

	CHECK(create_clean_tagged_repo(repo, "v1.0.0") == 0,
	      "create repo failed");
	CHECK(sync_ready_remotes(repo, root, "lifecycle", "v1.0.0") == 0,
	      "syncing lifecycle remotes failed");
	CHECK(harness_git_init(repo, "bad..branch", err, sizeof(err)) == -1,
	      "init with invalid branch must fail");
	CHECK(contains(err, "invalid branch name"),
	      "invalid branch error mismatch: %s", err);
	CHECK(harness_git_init(repo, NULL, err, sizeof(err)) == 0,
	      "init repo failed: %s", err);
	CHECK(harness_git_init(repo, NULL, err, sizeof(err)) == -1,
	      "repeated init must fail");
	CHECK(contains(err, "already initialized"),
	      "repeated init error mismatch: %s", err);
	CHECK(harness_git_preflight(err, sizeof(err)) == 0,
	      "preflight after repeated init should succeed: %s", err);

	CHECK(harness_git_stable_commit(small, sizeof(small)) == -1,
	      "small commit buffer must fail");
	CHECK(small[0] == '\0', "small commit buffer must stay empty");
	CHECK(harness_git_stable_tag(small, sizeof(small)) == -1,
	      "small tag buffer must fail");
	CHECK(small[0] == '\0', "small tag buffer must stay empty");
	harness_git_deinit();

	CHECK(create_repo(repo_no_tag) == 0, "create failing repo failed");
	CHECK(commit_file(repo_no_tag, "file.txt", "hello\n", "initial") == 0,
	      "commit failing repo failed");
	CHECK(sync_remote(repo_no_tag, root, "lifecycle-notag-origin.git",
			  "origin", NULL, 1, 0) == 0,
	      "syncing no-tag remote failed");
	CHECK(harness_git_init(repo_no_tag, NULL, err, sizeof(err)) == 0,
	      "init failing repo failed: %s", err);
	for (i = 0; i < (int)sizeof(tiny); i++)
		tiny[i] = 'X';
	CHECK(harness_git_preflight(tiny, sizeof(tiny)) == -1,
	      "no-tag preflight must fail");
	CHECK(tiny[sizeof(tiny) - 1] == '\0',
	      "small error buffer must be NUL-terminated");
	CHECK(strlen(tiny) == sizeof(tiny) - 1,
	      "small error buffer should be truncated to capacity-1");
	harness_git_deinit();
	return 0;
}

static int test_bare_repo(const char *root)
{
	char normal[PATH_MAX], bare[PATH_MAX], err[1024], out[256];
	char expected_commit[128], expected_tag[128];

	CHECK(join_path(normal, sizeof(normal), root, "normal") == 0,
	      "path too long");
	CHECK(join_path(bare, sizeof(bare), root, "bare.git") == 0,
	      "path too long");
	CHECK(create_clean_tagged_repo(normal, "v1.0.0") == 0,
	      "create normal repo failed");
	CHECK(get_head(normal, expected_commit, sizeof(expected_commit)) == 0,
	      "get head failed");
	snprintf(expected_tag, sizeof(expected_tag), "%s", "v1.0.0");

	CHECK(make_bare_remote(bare) == 0, "creating bare repo failed");
	CHECK(add_ssh_remote(bare, "origin", normal) == 0,
	      "adding origin remote to bare repo failed");
	CHECK(run_git(bare, "fetch", "origin",
		      "refs/heads/main:refs/heads/main",
		      "refs/tags/v1.0.0:refs/tags/v1.0.0", NULL) == 0,
	      "fetch into bare repo failed");

	CHECK(harness_git_init(bare, NULL, err, sizeof(err)) == 0,
	      "init bare repo failed: %s", err);
	CHECK(harness_git_preflight(err, sizeof(err)) == 0,
	      "bare repo preflight failed: %s", err);
	CHECK(harness_git_stable_commit(out, sizeof(out)) == 0,
	      "bare commit getter failed");
	CHECK(strcmp(out, expected_commit) == 0,
	      "bare commit mismatch: got '%s', expected '%s'", out,
	      expected_commit);
	CHECK(harness_git_stable_tag(out, sizeof(out)) == 0,
	      "bare tag getter failed");
	CHECK(strcmp(out, expected_tag) == 0,
	      "bare tag mismatch: got '%s', expected '%s'", out, expected_tag);
	harness_git_deinit();
	return 0;
}

static int test_remote_no_remotes(const char *root)
{
	char repo[PATH_MAX], err[1024], out[256];

	CHECK(join_path(repo, sizeof(repo), root, "no-remotes") == 0,
	      "path too long");
	CHECK(create_clean_tagged_repo(repo, "v1.0.0") == 0,
	      "creating repo failed");
	CHECK(harness_git_init(repo, NULL, err, sizeof(err)) == 0,
	      "init failed: %s", err);
	CHECK(harness_git_preflight(err, sizeof(err)) == -1,
	      "preflight without remotes must fail");
	CHECK(contains(err, "no configured remotes"),
	      "missing remotes error: %s", err);
	out[0] = 'x';
	CHECK(harness_git_stable_commit(out, sizeof(out)) == -1,
	      "commit getter must fail after failed preflight");
	CHECK(out[0] == '\0', "commit getter output must be empty");
	harness_git_deinit();
	return 0;
}

static int test_remote_url_counts(const char *root)
{
	char repo_zero[PATH_MAX], repo_multi[PATH_MAX], bare[PATH_MAX];
	char url[PATH_MAX], err[1024];

	CHECK(join_path(repo_zero, sizeof(repo_zero), root, "zero-urls") == 0,
	      "path too long");
	CHECK(join_path(bare, sizeof(bare), root, "unused.git") == 0,
	      "path too long");
	CHECK(create_clean_tagged_repo(repo_zero, "v1.0.0") == 0,
	      "creating zero-url repo failed");
	CHECK(add_ssh_remote(repo_zero, "origin", bare) == 0,
	      "adding origin failed");
	CHECK(run_git(repo_zero, "config", "--unset", "remote.origin.url",
		      NULL) == 0,
	      "unsetting remote URL failed");
	CHECK(harness_git_init(repo_zero, NULL, err, sizeof(err)) == 0,
	      "init zero-url repo failed: %s", err);
	CHECK(harness_git_preflight(err, sizeof(err)) == -1,
	      "zero-URL preflight must fail");
	CHECK(contains(err, "remote 'origin' has 0 fetch URLs"),
	      "missing zero-URL error: %s", err);
	harness_git_deinit();

	CHECK(join_path(repo_multi, sizeof(repo_multi), root,
			"multi-urls") == 0,
	      "path too long");
	CHECK(create_clean_tagged_repo(repo_multi, "v1.0.0") == 0,
	      "creating multi-url repo failed");
	CHECK(sync_remote(repo_multi, root, "multi-urls-origin.git", "origin",
			  "v1.0.0", 1, 1) == 0,
	      "syncing multi-url origin failed");
	CHECK(ssh_url_for_path(url, sizeof(url),
			       "/tmp/second-fetch-url.git") == 0,
	      "building second URL failed");
	CHECK(run_git(repo_multi, "config", "--add", "remote.origin.url", url,
		      NULL) == 0,
	      "adding second URL failed");
	CHECK(harness_git_init(repo_multi, NULL, err, sizeof(err)) == 0,
	      "init multi-url repo failed: %s", err);
	CHECK(harness_git_preflight(err, sizeof(err)) == -1,
	      "multi-URL preflight must fail");
	CHECK(contains(err, "remote 'origin' has 2 fetch URLs"),
	      "missing multi-URL error: %s", err);
	harness_git_deinit();
	return 0;
}

static int test_remote_missing_main(const char *root)
{
	char repo[PATH_MAX], err[1024];

	CHECK(join_path(repo, sizeof(repo), root, "missing-main") == 0,
	      "path too long");
	CHECK(create_clean_tagged_repo(repo, "v1.0.0") == 0,
	      "creating repo failed");
	CHECK(sync_remote(repo, root, "missing-main-origin.git", "origin",
			  "v1.0.0", 0, 1) == 0,
	      "syncing tag-only remote failed");
	CHECK(harness_git_init(repo, NULL, err, sizeof(err)) == 0,
	      "init failed: %s", err);
	CHECK(harness_git_preflight(err, sizeof(err)) == -1,
	      "missing-main preflight must fail");
	CHECK(contains(err, "remote 'origin': missing ref refs/heads/main"),
	      "missing main error: %s", err);
	harness_git_deinit();
	return 0;
}

static int test_remote_wrong_main(const char *root)
{
	char repo[PATH_MAX], other[PATH_MAX], bare[PATH_MAX];
	char expected[128], err[1024];

	CHECK(join_path(repo, sizeof(repo), root, "wrong-main") == 0,
	      "path too long");
	CHECK(join_path(other, sizeof(other), root, "wrong-main-other") == 0,
	      "path too long");
	CHECK(join_path(bare, sizeof(bare), root, "wrong-main-origin.git") == 0,
	      "path too long");
	CHECK(create_clean_tagged_repo(repo, "v1.0.0") == 0,
	      "creating repo failed");
	CHECK(make_bare_remote(bare) == 0, "creating bare failed");
	CHECK(add_ssh_remote(repo, "origin", bare) == 0, "adding remote failed");
	CHECK(push_remote_refs(repo, "origin", "v1.0.0", 0, 1) == 0,
	      "pushing tag failed");

	CHECK(create_repo(other) == 0, "creating other repo failed");
	CHECK(commit_file(other, "other.txt", "other\n", "other commit") == 0,
	      "committing other repo failed");
	CHECK(add_ssh_remote(other, "origin", bare) == 0,
	      "adding other remote failed");
	CHECK(push_remote_refs(other, "origin", NULL, 1, 0) == 0,
	      "pushing other main failed");

	CHECK(get_head(repo, expected, sizeof(expected)) == 0,
	      "get_head failed");
	CHECK(harness_git_init(repo, NULL, err, sizeof(err)) == 0,
	      "init failed: %s", err);
	CHECK(harness_git_preflight(err, sizeof(err)) == -1,
	      "wrong-main preflight must fail");
	CHECK(contains(err, "remote 'origin': refs/heads/main is"),
	      "missing wrong-main error: %s", err);
	CHECK(contains(err, expected),
	      "wrong-main error should include expected OID: %s", err);
	CHECK(!contains(err, "missing ref refs/tags/v1.0.0"),
	      "tag should not be reported missing: %s", err);
	harness_git_deinit();
	return 0;
}

static int test_remote_missing_tag(const char *root)
{
	char repo[PATH_MAX], err[1024];

	CHECK(join_path(repo, sizeof(repo), root, "missing-tag") == 0,
	      "path too long");
	CHECK(create_clean_tagged_repo(repo, "v1.0.0") == 0,
	      "creating repo failed");
	CHECK(sync_remote(repo, root, "missing-tag-origin.git", "origin", NULL,
			  1, 0) == 0,
	      "syncing main-only remote failed");
	CHECK(harness_git_init(repo, NULL, err, sizeof(err)) == 0,
	      "init failed: %s", err);
	CHECK(harness_git_preflight(err, sizeof(err)) == -1,
	      "missing-tag preflight must fail");
	CHECK(contains(err, "remote 'origin': missing ref refs/tags/v1.0.0"),
	      "missing tag error: %s", err);
	harness_git_deinit();
	return 0;
}

static int test_remote_wrong_tag_object(const char *root)
{
	char repo[PATH_MAX], bare[PATH_MAX], err[1024];

	CHECK(join_path(repo, sizeof(repo), root, "wrong-tag") == 0,
	      "path too long");
	CHECK(join_path(bare, sizeof(bare), root, "wrong-tag-origin.git") == 0,
	      "path too long");
	CHECK(create_repo(repo) == 0, "creating repo failed");
	CHECK(commit_file(repo, "file.txt", "hello\n", "initial") == 0,
	      "commit failed");
	CHECK(tag_annotated_message(repo, "v1.0.0", "release one") == 0,
	      "tagging failed");
	CHECK(make_bare_remote(bare) == 0, "creating bare failed");
	CHECK(add_ssh_remote(repo, "origin", bare) == 0, "adding remote failed");
	CHECK(push_remote_refs(repo, "origin", "v1.0.0", 1, 1) == 0,
	      "pushing main+tag failed");

	CHECK(run_git(repo, "tag", "-d", "v1.0.0", NULL) == 0,
	      "deleting local tag failed");
	CHECK(tag_annotated_message(repo, "v1.0.0", "release two") == 0,
	      "re-tagging failed");

	CHECK(harness_git_init(repo, NULL, err, sizeof(err)) == 0,
	      "init failed: %s", err);
	CHECK(harness_git_preflight(err, sizeof(err)) == -1,
	      "wrong-tag-object preflight must fail");
	CHECK(contains(err, "remote 'origin': refs/tags/v1.0.0 is"),
	      "missing wrong-tag error: %s", err);
	CHECK(contains(err, "expected annotated tag object"),
	      "missing expected tag object phrasing: %s", err);
	CHECK(!contains(err, "refs/heads/main is"),
	      "main should not be reported wrong: %s", err);
	CHECK(!contains(err, "^{} is"),
	      "peeled tag should still match: %s", err);
	harness_git_deinit();
	return 0;
}

static int test_remote_partial_failures(const char *root)
{
	char repo[PATH_MAX], err[1024];

	CHECK(join_path(repo, sizeof(repo), root, "partial") == 0,
	      "path too long");
	CHECK(create_clean_tagged_repo(repo, "v1.0.0") == 0,
	      "creating repo failed");
	CHECK(sync_remote(repo, root, "partial-origin.git", "origin", "v1.0.0", 1,
			  1) == 0,
	      "syncing origin failed");
	CHECK(sync_remote(repo, root, "partial-github.git", "github", NULL, 1,
			  0) == 0,
	      "syncing github failed");
	CHECK(harness_git_init(repo, NULL, err, sizeof(err)) == 0,
	      "init failed: %s", err);
	CHECK(harness_git_preflight(err, sizeof(err)) == -1,
	      "partial preflight must fail");
	CHECK(contains(err, "remote 'github': missing ref refs/tags/v1.0.0"),
	      "missing github tag error: %s", err);
	CHECK(!contains(err, "remote 'origin':"),
	      "synced origin must not be reported: %s", err);
	harness_git_deinit();
	return 0;
}

static int test_remote_transport_failure(const char *root)
{
	char repo[PATH_MAX], missing[PATH_MAX], err[1024];

	CHECK(join_path(repo, sizeof(repo), root, "transport-failure") == 0,
	      "path too long");
	CHECK(join_path(missing, sizeof(missing), root,
			"does-not-exist.git") == 0,
	      "path too long");
	CHECK(create_clean_tagged_repo(repo, "v1.0.0") == 0,
	      "creating repo failed");
	CHECK(add_ssh_remote(repo, "origin", missing) == 0,
	      "adding remote failed");
	CHECK(harness_git_init(repo, NULL, err, sizeof(err)) == 0,
	      "init failed: %s", err);
	CHECK(harness_git_preflight(err, sizeof(err)) == -1,
	      "transport-failure preflight must fail");
	CHECK(contains(err, "remote 'origin' query failed"),
	      "missing transport failure error: %s", err);
	harness_git_deinit();
	return 0;
}

static int test_combined_local_remote_failures(const char *root)
{
	char repo[PATH_MAX], other[PATH_MAX], bare[PATH_MAX];
	char path[PATH_MAX], expected[128], err[1024];

	CHECK(join_path(repo, sizeof(repo), root, "combined") == 0,
	      "path too long");
	CHECK(join_path(other, sizeof(other), root, "combined-other") == 0,
	      "path too long");
	CHECK(join_path(bare, sizeof(bare), root, "combined-origin.git") == 0,
	      "path too long");
	CHECK(create_repo(repo) == 0, "creating repo failed");
	CHECK(commit_file(repo, "file.txt", "hello\n", "initial") == 0,
	      "commit failed");
	CHECK(make_bare_remote(bare) == 0, "creating bare failed");
	CHECK(add_ssh_remote(repo, "origin", bare) == 0, "adding remote failed");

	CHECK(create_repo(other) == 0, "creating other repo failed");
	CHECK(commit_file(other, "other.txt", "other\n", "other commit") == 0,
	      "committing other repo failed");
	CHECK(add_ssh_remote(other, "origin", bare) == 0,
	      "adding other remote failed");
	CHECK(push_remote_refs(other, "origin", NULL, 1, 0) == 0,
	      "pushing other main failed");

	CHECK(get_head(repo, expected, sizeof(expected)) == 0,
	      "get_head failed");
	CHECK(run_git(repo, "checkout", "-b", "dev", NULL) == 0,
	      "checkout -b dev failed");
	CHECK(join_path(path, sizeof(path), repo, "untracked.txt") == 0,
	      "path too long");
	CHECK(write_file(path, "untracked\n") == 0,
	      "writing untracked file failed");

	CHECK(harness_git_init(repo, NULL, err, sizeof(err)) == 0,
	      "init failed: %s", err);
	CHECK(harness_git_preflight(err, sizeof(err)) == -1,
	      "combined preflight must fail");
	CHECK(contains(err, "current branch is 'dev'"),
	      "missing branch failure: %s", err);
	CHECK(contains(err, "working tree is not clean"),
	      "missing worktree failure: %s", err);
	CHECK(contains(err, "no tag points at HEAD"),
	      "missing tag failure: %s", err);
	CHECK(contains(err, "remote 'origin': refs/heads/main is"),
	      "missing remote failure: %s", err);
	CHECK(contains(err, expected),
	      "combined error should include expected OID: %s", err);
	harness_git_deinit();
	return 0;
}

static int test_custom_branch(const char *root)
{
	char repo[PATH_MAX], origin_bare[PATH_MAX], github_bare[PATH_MAX];
	char err[1024], out[256];

	CHECK(join_path(repo, sizeof(repo), root, "custom-branch") == 0,
	      "path too long");
	CHECK(join_path(origin_bare, sizeof(origin_bare), root,
			"custom-origin.git") == 0,
	      "path too long");
	CHECK(join_path(github_bare, sizeof(github_bare), root,
			"custom-github.git") == 0,
	      "path too long");
	CHECK(create_clean_tagged_repo(repo, "v1.0.0") == 0,
	      "creating custom branch repo failed");
	CHECK(run_git(repo, "branch", "-m", "main", "release", NULL) == 0,
	      "renaming branch failed");
	CHECK(make_bare_remote(origin_bare) == 0,
	      "creating origin bare failed");
	CHECK(make_bare_remote(github_bare) == 0,
	      "creating github bare failed");
	CHECK(add_ssh_remote(repo, "origin", origin_bare) == 0,
	      "adding origin failed");
	CHECK(add_ssh_remote(repo, "github", github_bare) == 0,
	      "adding github failed");
	CHECK(run_git(repo, "push", "origin",
		      "refs/heads/release:refs/heads/release",
		      "refs/tags/v1.0.0:refs/tags/v1.0.0", NULL) == 0,
	      "pushing origin failed");
	CHECK(run_git(repo, "push", "github",
		      "refs/heads/release:refs/heads/release",
		      "refs/tags/v1.0.0:refs/tags/v1.0.0", NULL) == 0,
	      "pushing github failed");

	CHECK(harness_git_init(repo, "release", err, sizeof(err)) == 0,
	      "init custom branch failed: %s", err);
	CHECK(harness_git_preflight(err, sizeof(err)) == 0,
	      "custom branch preflight failed: %s", err);
	CHECK(harness_git_stable_tag(out, sizeof(out)) == 0 &&
	      strcmp(out, "v1.0.0") == 0,
	      "custom branch tag getter failed");
	harness_git_deinit();

	CHECK(harness_git_init(repo, "main", err, sizeof(err)) == 0,
	      "re-init with main failed: %s", err);
	CHECK(harness_git_preflight(err, sizeof(err)) == -1,
	      "wrong expected branch preflight must fail");
	CHECK(contains(err, "current branch is 'release'"),
	      "missing actual branch name: %s", err);
	CHECK(contains(err, "expected 'main'"),
	      "missing expected branch name: %s", err);
	CHECK(contains(err, "remote 'origin': missing ref refs/heads/main"),
	      "missing custom branch remote failure: %s", err);
	harness_git_deinit();
	return 0;
}

struct test_case {
	const char *name;
	int (*run)(const char *root);
};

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

static char *resolve_git_binary(int argc, char **argv)
{
	char *resolved = resolve_runfile("PROVENANCE_TEST_GIT_RLOCATION",
					 "third_party/git/git");

	if (resolved)
		return resolved;
	if (argc > 1 && access(argv[1], X_OK) == 0)
		return strdup(argv[1]);
	return NULL;
}

static char *resolve_fake_ssh_binary(int argc, char **argv)
{
	char *resolved = resolve_runfile("PROVENANCE_FAKE_SSH_RLOCATION",
					 "third_party/git/provenance_fake_ssh");

	if (resolved)
		return resolved;
	if (argc > 2 && access(argv[2], X_OK) == 0)
		return strdup(argv[2]);
	return NULL;
}

static void set_vendored_exec_path(const char *git_binary)
{
	char *directory = strdup(git_binary);
	char *slash;

	if (!directory)
		return;
	slash = strrchr(directory, '/');
	if (!slash) {
		free(directory);
		return;
	}
	if (slash == directory)
		directory[1] = '\0';
	else
		*slash = '\0';
	setenv("GIT_EXEC_PATH", directory, 1);
	free(directory);
}

int main(int argc, char **argv)
{
	static const struct test_case cases[] = {
		{ "success_and_reinit", test_success },
		{ "dirty_tracked", test_dirty_tracked },
		{ "untracked_and_ignored", test_untracked_and_ignored },
		{ "branch_failures", test_branch_failures },
		{ "tag_failures", test_tag_failures },
		{ "multi_failure_aggregation", test_multi_failure },
		{ "lifecycle_and_errors", test_lifecycle_errors },
		{ "bare_repo", test_bare_repo },
		{ "remote_no_remotes", test_remote_no_remotes },
		{ "remote_url_counts", test_remote_url_counts },
		{ "remote_missing_main", test_remote_missing_main },
		{ "remote_wrong_main", test_remote_wrong_main },
		{ "remote_missing_tag", test_remote_missing_tag },
		{ "remote_wrong_tag_object", test_remote_wrong_tag_object },
		{ "remote_partial_failures", test_remote_partial_failures },
		{ "remote_transport_failure", test_remote_transport_failure },
		{ "combined_local_remote_failures",
		  test_combined_local_remote_failures },
		{ "custom_branch", test_custom_branch },
	};
	size_t i;
	int failed = 0;
	char *home_root;

	git_binary = resolve_git_binary(argc, argv);
	if (!git_binary) {
		fprintf(stderr,
			"could not resolve vendored git binary (rlocation/runfiles)\n");
		return 1;
	}
	fake_ssh_binary = resolve_fake_ssh_binary(argc, argv);
	if (!fake_ssh_binary) {
		fprintf(stderr, "could not resolve fake SSH helper\n");
		return 1;
	}

	home_root = make_temp_root();
	if (!home_root) {
		fprintf(stderr, "could not create HOME temp directory\n");
		return 1;
	}
	setenv("HOME", home_root, 1);
	setenv("GIT_CONFIG_NOSYSTEM", "1", 1);
	setenv("GIT_CONFIG_GLOBAL", "/dev/null", 1);
	setenv("GIT_TERMINAL_PROMPT", "0", 1);
	unsetenv("GIT_CONFIG");
	unsetenv("GIT_DIR");
	unsetenv("GIT_WORK_TREE");
	unsetenv("GIT_PREFIX");
	unsetenv("GIT_IMPLICIT_WORK_TREE");
	unsetenv("GIT_INDEX_FILE");
	unsetenv("GIT_OBJECT_DIRECTORY");
	unsetenv("GIT_ALTERNATE_OBJECT_DIRECTORIES");
	unsetenv("GIT_SSH_COMMAND");
	setenv("GIT_SSH", fake_ssh_binary, 1);
	setenv("GIT_SSH_VARIANT", "ssh", 1);
	setenv("PROVENANCE_FAKE_SSH_GIT", git_binary, 1);
	set_vendored_exec_path(git_binary);

	setenv("PATH", "/nonexistent", 1);

	for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		pid_t pid = fork();
		int status;

		if (pid < 0) {
			fprintf(stderr, "FORK FAIL %s: %s\n", cases[i].name,
				strerror(errno));
			failed++;
			continue;
		}
		if (pid == 0) {
			char *root = make_temp_root();
			int result;

			if (!root)
				_exit(2);
			result = cases[i].run(root);
			remove_tree(root);
			free(root);
			_exit(result == 0 ? 0 : 1);
		}
		if (waitpid(pid, &status, 0) < 0) {
			fprintf(stderr, "WAIT FAIL %s: %s\n", cases[i].name,
				strerror(errno));
			failed++;
		} else if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
			printf("PASS %s\n", cases[i].name);
		} else if (WIFSIGNALED(status)) {
			fprintf(stderr, "FAIL %s: killed by signal %d\n",
				cases[i].name, WTERMSIG(status));
			failed++;
		} else {
			fprintf(stderr, "FAIL %s: exit status %d\n",
				cases[i].name,
				WIFEXITED(status) ? WEXITSTATUS(status) : -1);
			failed++;
		}
	}

	remove_tree(home_root);
	free(home_root);
	free(git_binary);
	free(fake_ssh_binary);

	if (failed > 0) {
		fprintf(stderr, "%d test case(s) failed\n", failed);
		return 1;
	}
	printf("All %zu provenance test cases passed.\n",
	       sizeof(cases) / sizeof(cases[0]));
	return 0;
}
