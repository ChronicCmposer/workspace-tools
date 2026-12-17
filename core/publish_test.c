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

static char *publish_binary;
static char *git_binary;
static char *fake_ssh_binary;
static char *fake_bazel_binary;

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

static int read_file(const char *path, char *out, size_t out_size)
{
	FILE *file = fopen(path, "rb");
	size_t used;

	if (!file)
		return -1;
	used = fread(out, 1, out_size - 1, file);
	if (ferror(file)) {
		fclose(file);
		return -1;
	}
	out[used] = '\0';
	fclose(file);
	return 0;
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
	snprintf(root, size, "%s/publish-test-XXXXXX", tmp);
	if (!mkdtemp(root)) {
		free(root);
		return NULL;
	}
	return root;
}

static int make_dir(const char *path)
{
	if (mkdir(path, 0700) == 0)
		return 0;
	return errno == EEXIST ? 0 : -1;
}

static int make_dirs(const char *base, const char *a, const char *b)
{
	char path[PATH_MAX];
	int written;

	written = snprintf(path, sizeof(path), "%s/%s", base, a);
	if (written < 0 || (size_t)written >= sizeof(path))
		return -1;
	if (make_dir(path) != 0)
		return -1;
	if (!b)
		return 0;
	written = snprintf(path, sizeof(path), "%s/%s/%s", base, a, b);
	if (written < 0 || (size_t)written >= sizeof(path))
		return -1;
	return make_dir(path);
}

static int mkdir_recursive(const char *path)
{
	char buffer[PATH_MAX];
	size_t length;
	size_t i;

	if (strlen(path) + 1 > sizeof(buffer))
		return -1;
	strcpy(buffer, path);
	length = strlen(buffer);
	while (length > 1 && buffer[length - 1] == '/')
		buffer[--length] = '\0';
	for (i = 1; i <= length; i++) {
		if (buffer[i] != '/' && buffer[i] != '\0')
			continue;
		buffer[i] = '\0';
		if (make_dir(buffer) != 0)
			return -1;
		if (i == length)
			break;
		buffer[i] = '/';
	}
	return 0;
}

static int create_parent_dirs(const char *file_path)
{
	char parent[PATH_MAX];
	char *slash;

	if (strlen(file_path) + 1 > sizeof(parent))
		return -1;
	strcpy(parent, file_path);
	slash = strrchr(parent, '/');
	if (!slash)
		return 0;
	*slash = '\0';
	return mkdir_recursive(parent);
}

static int build_git_args(const char *repo, va_list args, char **argv,
			  int max_args)
{
	int argc = 0;

	if (max_args < 4)
		return -1;
	argv[argc++] = git_binary;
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

static int create_repo_named(const char *path, const char *branch)
{
	CHECK(make_dir(path) == 0, "mkdir(%s): %s", path, strerror(errno));
	CHECK(run_git(path, "init", "-b", branch, NULL) == 0,
	      "git init failed in %s", path);
	CHECK(run_git(path, "config", "user.name", "Publish Test", NULL) == 0,
	      "setting user.name failed");
	CHECK(run_git(path, "config", "user.email",
		      "publish@example.com", NULL) == 0,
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

static int make_bare_remote(const char *path)
{
	CHECK(make_dir(path) == 0, "mkdir(%s): %s", path, strerror(errno));
	CHECK(run_git(path, "init", "--bare", "-b", "main", NULL) == 0,
	      "git init --bare failed in %s", path);
	return 0;
}

static int add_ssh_remote(const char *repo, const char *remote_name,
			  const char *bare_path)
{
	char url[PATH_MAX];
	int written = snprintf(url, sizeof(url),
			       "ssh://git@example.invalid%s", bare_path);

	CHECK(written >= 0 && (size_t)written < sizeof(url),
	      "SSH URL too long for %s", bare_path);
	CHECK(run_git(repo, "remote", "add", remote_name, url, NULL) == 0,
	      "git remote add %s failed", remote_name);
	return 0;
}

static int push_remote_refs(const char *repo, const char *remote_name,
			    const char *branch, const char *tag,
			    int push_branch, int push_tag)
{
	char branch_refspec[PATH_MAX];
	char tag_refspec[PATH_MAX];

	snprintf(branch_refspec, sizeof(branch_refspec),
		 "refs/heads/%s:refs/heads/%s", branch, branch);
	snprintf(tag_refspec, sizeof(tag_refspec), "refs/tags/%s:refs/tags/%s",
		 tag ? tag : "", tag ? tag : "");
	if (push_branch && push_tag && tag)
		CHECK(run_git(repo, "push", remote_name, branch_refspec,
			      tag_refspec, NULL) == 0,
		      "git push %s failed", remote_name);
	else if (push_branch)
		CHECK(run_git(repo, "push", remote_name, branch_refspec,
			      NULL) == 0,
		      "git push %s failed", remote_name);
	else if (push_tag && tag)
		CHECK(run_git(repo, "push", remote_name, tag_refspec, NULL) ==
			      0,
		      "git push %s failed", remote_name);
	return 0;
}

static int sync_remote(const char *repo, const char *root,
		       const char *bare_basename, const char *remote_name,
		       const char *branch, const char *tag, int push_branch,
		       int push_tag)
{
	char bare_path[PATH_MAX];

	CHECK(join_path(bare_path, sizeof(bare_path), root,
			bare_basename) == 0,
	      "path too long");
	CHECK(make_bare_remote(bare_path) == 0, "creating bare remote failed");
	CHECK(add_ssh_remote(repo, remote_name, bare_path) == 0,
	      "adding remote %s failed", remote_name);
	CHECK(push_remote_refs(repo, remote_name, branch, tag, push_branch,
			       push_tag) == 0,
	      "syncing remote %s failed", remote_name);
	return 0;
}

static int sync_ready_remotes(const char *repo, const char *root,
			      const char *branch, const char *tag)
{
	CHECK(sync_remote(repo, root, "origin.git", "origin", branch, tag, 1,
			  1) == 0,
	      "syncing origin failed");
	CHECK(sync_remote(repo, root, "github.git", "github", branch, tag, 1,
			  1) == 0,
	      "syncing github failed");
	return 0;
}

static int create_ready_repo(const char *root, const char *branch,
			     const char *tag, char *repo_out,
			     size_t repo_out_size)
{
	char repo_path[PATH_MAX];

	CHECK(join_path(repo_path, sizeof(repo_path), root, "repo") == 0,
	      "path too long");
	CHECK(create_repo_named(repo_path, branch) == 0,
	      "creating repo failed");
	CHECK(commit_file(repo_path, "file.txt", "hello\n", "initial") == 0,
	      "committing failed");
	if (tag)
		CHECK(tag_annotated(repo_path, tag) == 0, "tagging failed");
	CHECK(sync_ready_remotes(repo_path, root, branch, tag) == 0,
	      "syncing remotes failed");
	if (strlen(repo_path) + 1 > repo_out_size)
		return -1;
	strcpy(repo_out, repo_path);
	return 0;
}

static void read_pipe(int fd, char *buf, size_t size)
{
	size_t used = 0;

	while (used + 1 < size) {
		ssize_t count = read(fd, buf + used, size - 1 - used);

		if (count <= 0)
			break;
		used += (size_t)count;
	}
	buf[used] = '\0';
	{
		char drain[256];

		while (read(fd, drain, sizeof(drain)) > 0)
			;
	}
	close(fd);
}

static int run_publish_args(const char *dir, char *const args[],
			    int arg_count, char *out, size_t out_size,
			    char *err, size_t err_size, int *exit_code)
{
	int out_pipe[2], err_pipe[2];
	pid_t pid;
	int i;

	if (arg_count > 16)
		return -1;
	if (pipe(out_pipe) < 0)
		return -1;
	if (pipe(err_pipe) < 0) {
		close(out_pipe[0]);
		close(out_pipe[1]);
		return -1;
	}
	pid = fork();
	if (pid < 0) {
		close(out_pipe[0]);
		close(out_pipe[1]);
		close(err_pipe[0]);
		close(err_pipe[1]);
		return -1;
	}
	if (pid == 0) {
		char *argv[18];

		close(out_pipe[0]);
		close(err_pipe[0]);
		dup2(out_pipe[1], STDOUT_FILENO);
		dup2(err_pipe[1], STDERR_FILENO);
		close(out_pipe[1]);
		close(err_pipe[1]);
		if (dir && chdir(dir) != 0)
			_exit(126);
		argv[0] = publish_binary;
		for (i = 0; i < arg_count; i++)
			argv[i + 1] = args[i];
		argv[arg_count + 1] = NULL;
		execv(publish_binary, argv);
		_exit(127);
	}
	close(out_pipe[1]);
	close(err_pipe[1]);
	read_pipe(out_pipe[0], out, out_size);
	read_pipe(err_pipe[0], err, err_size);
	*exit_code = wait_for_child(pid);
	return 0;
}

static int run_publish(const char *dir, char *const args[], int arg_count,
		       char *out, size_t out_size, char *err,
		       size_t err_size, int *exit_code)
{
	return run_publish_args(dir, args, arg_count, out, out_size, err,
				err_size, exit_code);
}

static int create_dir_runfiles(const char *root, const char *tag_name,
			       const char *targets_content,
			       const char *const *names,
			       const char *const *contents, int count,
			       char *out_path, size_t out_path_size)
{
	char base[PATH_MAX];
	char path[PATH_MAX];
	int i;

	if (snprintf(base, sizeof(base), "%s/%s", root, tag_name) >=
	    (int)sizeof(base))
		return -1;
	if (mkdir_recursive(base) != 0)
		return -1;
	if (targets_content) {
		if (snprintf(path, sizeof(path), "%s/publish/targets.txt",
			     base) >= (int)sizeof(path))
			return -1;
		if (create_parent_dirs(path) != 0 ||
		    write_file(path, targets_content) != 0)
			return -1;
	}
	if (count > 0 && mkdir_recursive(base) == 0) {
		char releases[PATH_MAX];

		if (snprintf(releases, sizeof(releases), "%s/releases",
			     base) >= (int)sizeof(releases))
			return -1;
		if (mkdir_recursive(releases) != 0)
			return -1;
	}
	for (i = 0; i < count; i++) {
		if (snprintf(path, sizeof(path), "%s/releases/%s", base,
			     names[i]) >= (int)sizeof(path))
			return -1;
		if (create_parent_dirs(path) != 0 ||
		    write_file(path, contents[i]) != 0)
			return -1;
	}
	if (strlen(base) + 1 > out_path_size)
		return -1;
	strcpy(out_path, base);
	return 0;
}

static int create_manifest_runfiles(const char *root,
				    const char *const *logical_names,
				    const char *const *physical_relatives,
				    const char *const *contents, int count,
				    const char *targets_logical,
				    const char *targets_physical_relative,
				    const char *targets_content,
				    char *manifest_out,
				    size_t manifest_out_size)
{
	char store[PATH_MAX];
	char manifest[PATH_MAX];
	FILE *file;
	int i;

	snprintf(store, sizeof(store), "%s/store", root);
	if (mkdir_recursive(store) != 0)
		return -1;
	snprintf(manifest, sizeof(manifest), "%s/manifest.txt", root);
	file = fopen(manifest, "wb");
	if (!file)
		return -1;

	if (targets_content) {
		char physical[PATH_MAX];

		snprintf(physical, sizeof(physical), "%s/%s", store,
			 targets_physical_relative);
		if (create_parent_dirs(physical) != 0 ||
		    write_file(physical, targets_content) != 0) {
			fclose(file);
			return -1;
		}
		fprintf(file, "%s %s\n", targets_logical, physical);
	}
	for (i = 0; i < count; i++) {
		char physical[PATH_MAX];

		snprintf(physical, sizeof(physical), "%s/%s", store,
			 physical_relatives[i]);
		if (create_parent_dirs(physical) != 0 ||
		    write_file(physical, contents[i]) != 0) {
			fclose(file);
			return -1;
		}
		fprintf(file, "%s %s\n", logical_names[i], physical);
	}
	fclose(file);
	if (strlen(manifest) + 1 > manifest_out_size)
		return -1;
	strcpy(manifest_out, manifest);
	return 0;
}

static void clear_publish_env(void)
{
	unsetenv("RUNFILES_DIR");
	unsetenv("RUNFILES_MANIFEST_FILE");
	unsetenv("BUILD_WORKSPACE_DIRECTORY");
	unsetenv("BUILD_WORKSPACE_NAME");
	unsetenv("TEST_WORKSPACE");
	unsetenv("BAZEL_RELEASE_CONFIG");
	unsetenv("BAZEL");
	unsetenv("BAZEL_COMMAND");
	unsetenv("FAKE_BAZEL_LOG");
	unsetenv("FAKE_BAZEL_CQUERY_EXIT");
	unsetenv("FAKE_BAZEL_BUILD_EXIT");
	unsetenv("FAKE_BAZEL_EXIT");
}

static int reset_env_for_case(const char *root)
{
	char home[PATH_MAX];
	char log[PATH_MAX];

	clear_publish_env();
	if (join_path(home, sizeof(home), root, "home") == 0)
		setenv("HOME", home, 1);
	if (join_path(log, sizeof(log), root, "bazel.log") == 0)
		setenv("FAKE_BAZEL_LOG", log, 1);
	setenv("BAZEL", fake_bazel_binary, 1);
	setenv("PATH", "/nonexistent", 1);
	return 0;
}

static int setup_single_archive(const char *root, const char *targets,
				const char *archive_name, const char *content,
				char *runfiles_out, size_t runfiles_out_size)
{
	const char *names[1];
	const char *contents[1];

	names[0] = archive_name;
	contents[0] = content;
	return create_dir_runfiles(root, "runfiles", targets, names, contents,
				   1, runfiles_out, runfiles_out_size);
}

static int expect_no_copy(const char *root, const char *filename)
{
	char path[PATH_MAX];

	if (snprintf(path, sizeof(path), "%s/home/Downloads/%s", root,
		     filename) >= (int)sizeof(path))
		return 0;
	return access(path, F_OK) != 0;
}

/* ------------------------------------------------------------------ */
/* Individual test cases                                               */
/* ------------------------------------------------------------------ */

static int test_dir_runfiles_success(const char *root)
{
	char repo[PATH_MAX], runfiles[PATH_MAX], out[8192], err[4096];
	char expected[8192];
	char *args[] = { "--bazel", fake_bazel_binary };
	char log[PATH_MAX], log_content[8192];
	int exit_code = -1;

	CHECK(reset_env_for_case(root) == 0, "reset env failed");
	CHECK(create_ready_repo(root, "main", "v1.2.3", repo, sizeof(repo)) ==
		      0,
	      "creating repo failed");
	CHECK(setup_single_archive(root, "//release:linters_c_aarch64\n",
				   "foo.tar.gz", "abc", runfiles,
				   sizeof(runfiles)) == 0,
	      "creating runfiles failed");
	setenv("RUNFILES_DIR", runfiles, 1);
	setenv("BUILD_WORKSPACE_DIRECTORY", repo, 1);

	CHECK(run_publish(repo, args, 2, out, sizeof(out), err, sizeof(err),
			  &exit_code) == 0,
	      "running publish failed");
	CHECK(exit_code == 0, "exit code = %d, stderr: %s", exit_code, err);
	CHECK(err[0] == '\0', "stderr = '%s', want empty", err);
	snprintf(expected, sizeof(expected),
		 "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad  %s/home/Downloads/foo-v1.2.3.tar.gz\n",
		 root);
	CHECK(strcmp(out, expected) == 0, "stdout = '%s', want '%s'", out,
	      expected);

	{
		char content[64];
		char dest[PATH_MAX];

		snprintf(dest, sizeof(dest),
			 "%s/home/Downloads/foo-v1.2.3.tar.gz", root);
		CHECK(read_file(dest, content, sizeof(content)) == 0,
		      "reading copied file failed");
		CHECK(strcmp(content, "abc") == 0, "content = '%s'", content);
	}
	CHECK(join_path(log, sizeof(log), root, "bazel.log") == 0,
	      "path too long");
	CHECK(read_file(log, log_content, sizeof(log_content)) == 0,
	      "reading bazel log failed");
	CHECK(contains(log_content, "cquery\t--output=files\t--config=release\t//release:linters_c_aarch64"),
	      "missing cquery invocation: %s", log_content);
	CHECK(contains(log_content, "build\t--check_up_to_date\t--config=release\t//release:linters_c_aarch64"),
	      "missing build invocation: %s", log_content);
	CHECK(contains(log_content, repo), "bazel not run from workspace %s: %s",
	      repo, log_content);
	return 0;
}

static int test_manifest_runfiles_nested_physical(const char *root)
{
	char repo[PATH_MAX], manifest[PATH_MAX], out[8192], err[4096];
	char content_foo[64], content_bar[64];
	char *args[] = { "--bazel", fake_bazel_binary };
	const char *logical[2];
	const char *physical[2];
	const char *contents[2];
	int exit_code = -1;
	char dest_foo[PATH_MAX], dest_bar[PATH_MAX];

	CHECK(reset_env_for_case(root) == 0, "reset env failed");
	CHECK(create_ready_repo(root, "main", "v1.2.3", repo, sizeof(repo)) ==
		      0,
	      "creating repo failed");
	/* foo via _main prefix, bar via workspace-name prefix; physical
	 * paths are nested and use unrelated object names. */
	logical[0] = "_main/releases/foo.tar.gz";
	logical[1] = "workspace-tools/releases/bar.zip";
	physical[0] = "nested/deep/object-one.bin";
	physical[1] = "nested/other/object-two.bin";
	contents[0] = "abc";
	contents[1] = "hello\n";
	CHECK(create_manifest_runfiles(root, logical, physical, contents, 2,
				       "_main/publish/targets.txt",
				       "nested/targets-manifest.txt",
				       "//release:a\n//release:b\n", manifest,
				       sizeof(manifest)) == 0,
	      "creating manifest fixtures failed");
	setenv("RUNFILES_MANIFEST_FILE", manifest, 1);
	setenv("BUILD_WORKSPACE_DIRECTORY", repo, 1);
	CHECK(run_publish(repo, args, 2, out, sizeof(out), err, sizeof(err),
			  &exit_code) == 0,
	      "running publish failed");
	CHECK(exit_code == 0, "exit code = %d, stderr: %s", exit_code, err);
	CHECK(err[0] == '\0', "stderr = '%s'", err);
	snprintf(dest_bar, sizeof(dest_bar),
		 "%s/home/Downloads/bar-v1.2.3.zip", root);
	snprintf(dest_foo, sizeof(dest_foo),
		 "%s/home/Downloads/foo-v1.2.3.tar.gz", root);
	CHECK(contains(out, "5891b5b522d5df086d0ff0b110fbd9d21bb4fc7163af34d08286a2e846f6be03  "),
	      "missing hello sha line: %s", out);
	CHECK(contains(out, dest_bar), "missing bar dest: %s", out);
	CHECK(contains(out, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad  "),
	      "missing abc sha line: %s", out);
	CHECK(contains(out, dest_foo), "missing foo dest: %s", out);
	CHECK(read_file(dest_foo, content_foo, sizeof(content_foo)) == 0,
	      "reading foo failed");
	CHECK(strcmp(content_foo, "abc") == 0, "foo content = '%s'",
	      content_foo);
	CHECK(read_file(dest_bar, content_bar, sizeof(content_bar)) == 0,
	      "reading bar failed");
	CHECK(strcmp(content_bar, "hello\n") == 0, "bar content = '%s'",
	      content_bar);
	return 0;
}

static int test_missing_targets_manifest(const char *root)
{
	char repo[PATH_MAX], runfiles[PATH_MAX], out[4096], err[4096];
	char *args[] = { "--bazel", fake_bazel_binary };
	const char *names[1] = { "foo.tar.gz" };
	const char *contents[1] = { "abc" };
	int exit_code = -1;

	CHECK(reset_env_for_case(root) == 0, "reset env failed");
	CHECK(create_ready_repo(root, "main", "v1.2.3", repo, sizeof(repo)) ==
		      0,
	      "creating repo failed");
	CHECK(create_dir_runfiles(root, "runfiles", NULL, names, contents, 1,
				  runfiles, sizeof(runfiles)) == 0,
	      "creating runfiles failed");
	setenv("RUNFILES_DIR", runfiles, 1);
	setenv("BUILD_WORKSPACE_DIRECTORY", repo, 1);
	CHECK(run_publish(repo, args, 2, out, sizeof(out), err, sizeof(err),
			  &exit_code) == 0,
	      "running publish failed");
	CHECK(exit_code != 0, "exit code = 0, want nonzero");
	CHECK(contains(err, "missing target manifest"), "stderr: %s", err);
	CHECK(out[0] == '\0', "stdout = '%s', want empty", out);
	CHECK(expect_no_copy(root, "foo-v1.2.3.tar.gz"),
	      "archive must not be copied");
	return 0;
}

static int test_empty_targets_manifest(const char *root)
{
	char repo[PATH_MAX], runfiles[PATH_MAX], out[4096], err[4096];
	char *args[] = { "--bazel", fake_bazel_binary };
	int exit_code = -1;

	CHECK(reset_env_for_case(root) == 0, "reset env failed");
	CHECK(create_ready_repo(root, "main", "v1.2.3", repo, sizeof(repo)) ==
		      0,
	      "creating repo failed");
	CHECK(setup_single_archive(root, "   \n\n", "foo.tar.gz", "abc",
				   runfiles, sizeof(runfiles)) == 0,
	      "creating runfiles failed");
	setenv("RUNFILES_DIR", runfiles, 1);
	setenv("BUILD_WORKSPACE_DIRECTORY", repo, 1);
	CHECK(run_publish(repo, args, 2, out, sizeof(out), err, sizeof(err),
			  &exit_code) == 0,
	      "running publish failed");
	CHECK(exit_code != 0, "exit code = 0, want nonzero");
	CHECK(contains(err, "is empty"), "stderr: %s", err);
	CHECK(expect_no_copy(root, "foo-v1.2.3.tar.gz"),
	      "archive must not be copied");
	return 0;
}

static int test_missing_archives(const char *root)
{
	char repo[PATH_MAX], runfiles[PATH_MAX], out[4096], err[4096];
	char *args[] = { "--bazel", fake_bazel_binary };
	int exit_code = -1;

	CHECK(reset_env_for_case(root) == 0, "reset env failed");
	CHECK(create_ready_repo(root, "main", "v1.2.3", repo, sizeof(repo)) ==
		      0,
	      "creating repo failed");
	CHECK(create_dir_runfiles(root, "runfiles", "//release:a\n", NULL,
				  NULL, 0, runfiles, sizeof(runfiles)) == 0,
	      "creating runfiles failed");
	setenv("RUNFILES_DIR", runfiles, 1);
	setenv("BUILD_WORKSPACE_DIRECTORY", repo, 1);
	CHECK(run_publish(repo, args, 2, out, sizeof(out), err, sizeof(err),
			  &exit_code) == 0,
	      "running publish failed");
	CHECK(exit_code != 0, "exit code = 0, want nonzero");
	CHECK(contains(err, "no archive files found"), "stderr: %s", err);
	return 0;
}

static int test_duplicate_archive_basenames(const char *root)
{
	char repo[PATH_MAX], manifest[PATH_MAX], out[4096], err[4096];
	char *args[] = { "--bazel", fake_bazel_binary };
	const char *logical[2] = { "releases/a/foo.tar.gz",
				   "releases/b/foo.tar.gz" };
	const char *physical[2] = { "nested/a.bin", "nested/b.bin" };
	const char *contents[2] = { "one", "two" };
	int exit_code = -1;

	CHECK(reset_env_for_case(root) == 0, "reset env failed");
	CHECK(create_ready_repo(root, "main", "v1.2.3", repo, sizeof(repo)) ==
		      0,
	      "creating repo failed");
	CHECK(create_manifest_runfiles(root, logical, physical, contents, 2,
				       "publish/targets.txt",
				       "nested/targets.txt", "//r:a\n",
				       manifest, sizeof(manifest)) == 0,
	      "creating manifest fixtures failed");
	setenv("RUNFILES_MANIFEST_FILE", manifest, 1);
	setenv("BUILD_WORKSPACE_DIRECTORY", repo, 1);
	CHECK(run_publish(repo, args, 2, out, sizeof(out), err, sizeof(err),
			  &exit_code) == 0,
	      "running publish failed");
	CHECK(exit_code != 0, "exit code = 0, want nonzero");
	CHECK(contains(err, "duplicate archive basename"),
	      "stderr: %s", err);
	CHECK(expect_no_copy(root, "foo-v1.2.3.tar.gz"),
	      "archive must not be copied");
	return 0;
}

static int test_git_dirty_tree(const char *root)
{
	char repo[PATH_MAX], runfiles[PATH_MAX], dirty[PATH_MAX];
	char out[4096], err[4096];
	char *args[] = { "--bazel", fake_bazel_binary };
	int exit_code = -1;

	CHECK(reset_env_for_case(root) == 0, "reset env failed");
	CHECK(create_ready_repo(root, "main", "v1.2.3", repo, sizeof(repo)) ==
		      0,
	      "creating repo failed");
	CHECK(join_path(dirty, sizeof(dirty), repo, "untracked.txt") == 0,
	      "path too long");
	CHECK(write_file(dirty, "dirty\n") == 0, "writing dirty failed");
	CHECK(setup_single_archive(root, "//r:a\n", "foo.tar.gz", "abc",
				   runfiles, sizeof(runfiles)) == 0,
	      "creating runfiles failed");
	setenv("RUNFILES_DIR", runfiles, 1);
	setenv("BUILD_WORKSPACE_DIRECTORY", repo, 1);
	CHECK(run_publish(repo, args, 2, out, sizeof(out), err, sizeof(err),
			  &exit_code) == 0,
	      "running publish failed");
	CHECK(exit_code != 0, "exit code = 0, want nonzero");
	CHECK(contains(err, "working tree is not clean"), "stderr: %s", err);
	CHECK(expect_no_copy(root, "foo-v1.2.3.tar.gz"),
	      "archive must not be copied");
	return 0;
}

static int test_git_detached_head(const char *root)
{
	char repo[PATH_MAX], runfiles[PATH_MAX], out[4096], err[4096];
	char *args[] = { "--bazel", fake_bazel_binary };
	int exit_code = -1;

	CHECK(reset_env_for_case(root) == 0, "reset env failed");
	CHECK(create_ready_repo(root, "main", "v1.2.3", repo, sizeof(repo)) ==
		      0,
	      "creating repo failed");
	CHECK(run_git(repo, "checkout", "--detach", "HEAD", NULL) == 0,
	      "detach failed");
	CHECK(setup_single_archive(root, "//r:a\n", "foo.tar.gz", "abc",
				   runfiles, sizeof(runfiles)) == 0,
	      "creating runfiles failed");
	setenv("RUNFILES_DIR", runfiles, 1);
	setenv("BUILD_WORKSPACE_DIRECTORY", repo, 1);
	CHECK(run_publish(repo, args, 2, out, sizeof(out), err, sizeof(err),
			  &exit_code) == 0,
	      "running publish failed");
	CHECK(exit_code != 0, "exit code = 0, want nonzero");
	CHECK(contains(err, "HEAD is detached"), "stderr: %s", err);
	CHECK(expect_no_copy(root, "foo-v1.2.3.tar.gz"),
	      "archive must not be copied");
	return 0;
}

static int test_git_wrong_branch(const char *root)
{
	char repo[PATH_MAX], runfiles[PATH_MAX], out[4096], err[4096];
	char *args[] = { "--bazel", fake_bazel_binary };
	int exit_code = -1;

	CHECK(reset_env_for_case(root) == 0, "reset env failed");
	CHECK(create_ready_repo(root, "main", "v1.2.3", repo, sizeof(repo)) ==
		      0,
	      "creating repo failed");
	CHECK(run_git(repo, "checkout", "-b", "dev", NULL) == 0,
	      "checkout dev failed");
	CHECK(setup_single_archive(root, "//r:a\n", "foo.tar.gz", "abc",
				   runfiles, sizeof(runfiles)) == 0,
	      "creating runfiles failed");
	setenv("RUNFILES_DIR", runfiles, 1);
	setenv("BUILD_WORKSPACE_DIRECTORY", repo, 1);
	CHECK(run_publish(repo, args, 2, out, sizeof(out), err, sizeof(err),
			  &exit_code) == 0,
	      "running publish failed");
	CHECK(exit_code != 0, "exit code = 0, want nonzero");
	CHECK(contains(err, "current branch is 'dev'"), "stderr: %s", err);
	CHECK(contains(err, "expected 'main'"), "stderr: %s", err);
	return 0;
}

static int test_git_missing_tag(const char *root)
{
	char repo[PATH_MAX], runfiles[PATH_MAX], out[4096], err[4096];
	char *args[] = { "--bazel", fake_bazel_binary };
	int exit_code = -1;

	CHECK(reset_env_for_case(root) == 0, "reset env failed");
	CHECK(create_ready_repo(root, "main", NULL, repo, sizeof(repo)) == 0,
	      "creating repo failed");
	CHECK(setup_single_archive(root, "//r:a\n", "foo.tar.gz", "abc",
				   runfiles, sizeof(runfiles)) == 0,
	      "creating runfiles failed");
	setenv("RUNFILES_DIR", runfiles, 1);
	setenv("BUILD_WORKSPACE_DIRECTORY", repo, 1);
	CHECK(run_publish(repo, args, 2, out, sizeof(out), err, sizeof(err),
			  &exit_code) == 0,
	      "running publish failed");
	CHECK(exit_code != 0, "exit code = 0, want nonzero");
	CHECK(contains(err, "no tag points at HEAD"), "stderr: %s", err);
	return 0;
}

static int test_git_multiple_tags(const char *root)
{
	char repo[PATH_MAX], runfiles[PATH_MAX], out[4096], err[4096];
	char *args[] = { "--bazel", fake_bazel_binary };
	int exit_code = -1;

	CHECK(reset_env_for_case(root) == 0, "reset env failed");
	CHECK(create_ready_repo(root, "main", "v1.2.3", repo, sizeof(repo)) ==
		      0,
	      "creating repo failed");
	CHECK(tag_annotated(repo, "v1.3.0") == 0, "second tag failed");
	CHECK(setup_single_archive(root, "//r:a\n", "foo.tar.gz", "abc",
				   runfiles, sizeof(runfiles)) == 0,
	      "creating runfiles failed");
	setenv("RUNFILES_DIR", runfiles, 1);
	setenv("BUILD_WORKSPACE_DIRECTORY", repo, 1);
	CHECK(run_publish(repo, args, 2, out, sizeof(out), err, sizeof(err),
			  &exit_code) == 0,
	      "running publish failed");
	CHECK(exit_code != 0, "exit code = 0, want nonzero");
	CHECK(contains(err, "multiple tags point at HEAD"), "stderr: %s",
	      err);
	return 0;
}

static int test_git_lightweight_tag(const char *root)
{
	char repo[PATH_MAX], runfiles[PATH_MAX], out[4096], err[4096];
	char *args[] = { "--bazel", fake_bazel_binary };
	int exit_code = -1;

	char repo_path[PATH_MAX];

	CHECK(reset_env_for_case(root) == 0, "reset env failed");
	CHECK(join_path(repo_path, sizeof(repo_path), root, "repo") == 0,
	      "path too long");
	CHECK(create_repo_named(repo_path, "main") == 0,
	      "creating repo failed");
	CHECK(commit_file(repo_path, "file.txt", "hello\n", "initial") == 0,
	      "committing failed");
	CHECK(tag_lightweight(repo_path, "v1.2.3") == 0,
	      "lightweight tag failed");
	CHECK(sync_ready_remotes(repo_path, root, "main", "v1.2.3") == 0,
	      "syncing failed");
	strcpy(repo, repo_path);
	CHECK(setup_single_archive(root, "//r:a\n", "foo.tar.gz", "abc",
				   runfiles, sizeof(runfiles)) == 0,
	      "creating runfiles failed");
	setenv("RUNFILES_DIR", runfiles, 1);
	setenv("BUILD_WORKSPACE_DIRECTORY", repo, 1);
	CHECK(run_publish(repo, args, 2, out, sizeof(out), err, sizeof(err),
			  &exit_code) == 0,
	      "running publish failed");
	CHECK(exit_code != 0, "exit code = 0, want nonzero");
	CHECK(contains(err, "lightweight tag"), "stderr: %s", err);
	return 0;
}

static int test_git_unsynced_remotes(const char *root)
{
	char repo[PATH_MAX], runfiles[PATH_MAX], out[4096], err[4096];
	char *args[] = { "--bazel", fake_bazel_binary };
	char github_bare[PATH_MAX];
	int exit_code = -1;

	CHECK(reset_env_for_case(root) == 0, "reset env failed");
	CHECK(join_path(repo, sizeof(repo), root, "repo") == 0,
	      "path too long");
	CHECK(create_repo_named(repo, "main") == 0,
	      "creating repo failed");
	CHECK(commit_file(repo, "file.txt", "hello\n", "initial") == 0,
	      "committing failed");
	CHECK(tag_annotated(repo, "v1.0.0") == 0, "tag failed");
	CHECK(sync_remote(repo, root, "origin.git", "origin", "main",
			  "v1.0.0", 1, 1) == 0,
	      "origin sync failed");
	CHECK(join_path(github_bare, sizeof(github_bare), root, "github.git") ==
		      0,
	      "path too long");
	CHECK(make_bare_remote(github_bare) == 0, "github bare failed");
	CHECK(add_ssh_remote(repo, "github", github_bare) == 0,
	      "adding github failed");
	CHECK(push_remote_refs(repo, "github", "main", NULL, 1, 0) == 0,
	      "github branch push failed");
	CHECK(setup_single_archive(root, "//r:a\n", "foo.tar.gz", "abc",
				   runfiles, sizeof(runfiles)) == 0,
	      "creating runfiles failed");
	setenv("RUNFILES_DIR", runfiles, 1);
	setenv("BUILD_WORKSPACE_DIRECTORY", repo, 1);
	CHECK(run_publish(repo, args, 2, out, sizeof(out), err, sizeof(err),
			  &exit_code) == 0,
	      "running publish failed");
	CHECK(exit_code != 0, "exit code = 0, want nonzero");
	CHECK(contains(err, "remote 'github': missing ref refs/tags/v1.0.0"),
	      "stderr: %s", err);
	return 0;
}

static int test_custom_branch(const char *root)
{
	char repo[PATH_MAX], runfiles[PATH_MAX], out[8192], err[4096];
	char *default_args[] = { "--bazel", fake_bazel_binary };
	char *custom_args[] = { "--bazel", fake_bazel_binary, "--branch",
				"release" };
	int exit_code = -1;

	CHECK(reset_env_for_case(root) == 0, "reset env failed");
	CHECK(create_ready_repo(root, "release", "v2.0.0", repo,
				sizeof(repo)) == 0,
	      "creating repo failed");
	CHECK(setup_single_archive(root, "//r:a\n", "foo.tar.gz", "abc",
				   runfiles, sizeof(runfiles)) == 0,
	      "creating runfiles failed");
	setenv("RUNFILES_DIR", runfiles, 1);
	setenv("BUILD_WORKSPACE_DIRECTORY", repo, 1);

	CHECK(run_publish(repo, default_args, 2, out, sizeof(out), err,
			  sizeof(err), &exit_code) == 0,
	      "running publish failed");
	CHECK(exit_code != 0, "default branch on release branch must fail");
	CHECK(contains(err, "expected 'main'"), "stderr: %s", err);

	out[0] = '\0';
	err[0] = '\0';
	CHECK(run_publish(repo, custom_args, 4, out, sizeof(out), err,
			  sizeof(err), &exit_code) == 0,
	      "running publish failed");
	CHECK(exit_code == 0, "exit code = %d, stderr: %s", exit_code, err);
	CHECK(contains(out, "foo-v2.0.0.tar.gz"), "stdout: %s", out);
	return 0;
}

static int test_freshness_failure_cquery(const char *root)
{
	char repo[PATH_MAX], runfiles[PATH_MAX], out[4096], err[4096];
	char *args[] = { "--bazel", fake_bazel_binary };
	int exit_code = -1;
	char log[PATH_MAX], log_content[4096];

	CHECK(reset_env_for_case(root) == 0, "reset env failed");
	CHECK(create_ready_repo(root, "main", "v1.2.3", repo, sizeof(repo)) ==
		      0,
	      "creating repo failed");
	CHECK(setup_single_archive(root, "//release:linters_c_aarch64\n",
				   "foo.tar.gz", "abc", runfiles,
				   sizeof(runfiles)) == 0,
	      "creating runfiles failed");
	setenv("RUNFILES_DIR", runfiles, 1);
	setenv("BUILD_WORKSPACE_DIRECTORY", repo, 1);
	setenv("FAKE_BAZEL_CQUERY_EXIT", "3", 1);
	CHECK(run_publish(repo, args, 2, out, sizeof(out), err, sizeof(err),
			  &exit_code) == 0,
	      "running publish failed");
	CHECK(exit_code != 0, "exit code = 0, want nonzero");
	CHECK(out[0] == '\0', "stdout = '%s', want empty", out);
	CHECK(contains(err, "stale"), "stderr missing stale: %s", err);
	CHECK(contains(err, "//release:linters_c_aarch64"),
	      "stderr missing target: %s", err);
	CHECK(contains(err, "bazel build --config=release"),
	      "stderr missing rebuild suggestion: %s", err);
	CHECK(expect_no_copy(root, "foo-v1.2.3.tar.gz"),
	      "archive must not be copied");
	CHECK(join_path(log, sizeof(log), root, "bazel.log") == 0,
	      "path too long");
	CHECK(read_file(log, log_content, sizeof(log_content)) == 0,
	      "reading log failed");
	CHECK(contains(log_content, "cquery\t"), "%s", log_content);
	CHECK(!contains(log_content, "build\t"),
	      "build must not run after cquery failure: %s", log_content);
	return 0;
}

static int test_freshness_failure_build(const char *root)
{
	char repo[PATH_MAX], runfiles[PATH_MAX], out[4096], err[4096];
	char *args[] = { "--bazel", fake_bazel_binary };
	int exit_code = -1;
	char log[PATH_MAX], log_content[4096];

	CHECK(reset_env_for_case(root) == 0, "reset env failed");
	CHECK(create_ready_repo(root, "main", "v1.2.3", repo, sizeof(repo)) ==
		      0,
	      "creating repo failed");
	CHECK(setup_single_archive(root, "//release:a\n//release:b\n",
				   "foo.tar.gz", "abc", runfiles,
				   sizeof(runfiles)) == 0,
	      "creating runfiles failed");
	setenv("RUNFILES_DIR", runfiles, 1);
	setenv("BUILD_WORKSPACE_DIRECTORY", repo, 1);
	setenv("FAKE_BAZEL_BUILD_EXIT", "1", 1);
	CHECK(run_publish(repo, args, 2, out, sizeof(out), err, sizeof(err),
			  &exit_code) == 0,
	      "running publish failed");
	CHECK(exit_code != 0, "exit code = 0, want nonzero");
	CHECK(out[0] == '\0', "stdout = '%s', want empty", out);
	CHECK(contains(err, "stale"), "stderr: %s", err);
	CHECK(contains(err, "//release:a //release:b"), "stderr: %s", err);
	CHECK(contains(err, "bazel build --config=release //release:a //release:b"),
	      "stderr: %s", err);
	CHECK(expect_no_copy(root, "foo-v1.2.3.tar.gz"),
	      "archive must not be copied");
	CHECK(join_path(log, sizeof(log), root, "bazel.log") == 0,
	      "path too long");
	CHECK(read_file(log, log_content, sizeof(log_content)) == 0,
	      "reading log failed");
	CHECK(contains(log_content, "cquery\t") &&
		      contains(log_content, "build\t"),
	      "expected both commands: %s", log_content);
	return 0;
}

static int test_release_config_handling(const char *root)
{
	char repo[PATH_MAX], runfiles[PATH_MAX], out[8192], err[4096];
	char *default_args[] = { "--bazel", fake_bazel_binary };
	char *cli_args[] = { "--bazel", fake_bazel_binary,
			     "--release-config", "from-cli" };
	char *empty_cli[] = { "--release-config", "" };
	char log[PATH_MAX], log_content[8192];
	int exit_code = -1;

	CHECK(reset_env_for_case(root) == 0, "reset env failed");
	CHECK(create_ready_repo(root, "main", "v1.2.3", repo, sizeof(repo)) ==
		      0,
	      "creating repo failed");
	CHECK(setup_single_archive(root, "//release:a\n", "foo.tar.gz",
				   "abc", runfiles, sizeof(runfiles)) == 0,
	      "creating runfiles failed");
	setenv("RUNFILES_DIR", runfiles, 1);
	setenv("BUILD_WORKSPACE_DIRECTORY", repo, 1);

	/* default */
	CHECK(run_publish(repo, default_args, 2, out, sizeof(out), err,
			  sizeof(err), &exit_code) == 0,
	      "run failed");
	CHECK(exit_code == 0, "exit=%d err=%s", exit_code, err);
	join_path(log, sizeof(log), root, "bazel.log");
	CHECK(read_file(log, log_content, sizeof(log_content)) == 0,
	      "read log failed");
	CHECK(contains(log_content, "--config=release"),
	      "default config missing: %s", log_content);

	/* env override */
	unlink(log);
	setenv("BAZEL_RELEASE_CONFIG", "from-env", 1);
	out[0] = '\0';
	err[0] = '\0';
	CHECK(run_publish(repo, default_args, 2, out, sizeof(out), err,
			  sizeof(err), &exit_code) == 0,
	      "run failed");
	CHECK(exit_code == 0, "exit=%d err=%s", exit_code, err);
	CHECK(read_file(log, log_content, sizeof(log_content)) == 0,
	      "read log failed");
	CHECK(contains(log_content, "--config=from-env") &&
		      !contains(log_content, "--config=release"),
	      "env config missing: %s", log_content);

	/* CLI beats env */
	unlink(log);
	out[0] = '\0';
	err[0] = '\0';
	CHECK(run_publish(repo, cli_args, 4, out, sizeof(out), err,
			  sizeof(err), &exit_code) == 0,
	      "run failed");
	CHECK(exit_code == 0, "exit=%d err=%s", exit_code, err);
	CHECK(read_file(log, log_content, sizeof(log_content)) == 0,
	      "read log failed");
	CHECK(contains(log_content, "--config=from-cli") &&
		      !contains(log_content, "--config=from-env"),
	      "cli config missing: %s", log_content);

	/* empty env fails loudly and does not run bazel */
	unlink(log);
	setenv("BAZEL_RELEASE_CONFIG", "", 1);
	out[0] = '\0';
	err[0] = '\0';
	CHECK(run_publish(repo, default_args, 2, out, sizeof(out), err,
			  sizeof(err), &exit_code) == 0,
	      "run failed");
	CHECK(exit_code != 0, "empty env config must fail");
	CHECK(contains(err, "BAZEL_RELEASE_CONFIG"), "stderr: %s", err);
	CHECK(access(log, F_OK) != 0, "bazel must not be invoked");
	unsetenv("BAZEL_RELEASE_CONFIG");

	/* empty CLI value rejected as invalid usage */
	out[0] = '\0';
	err[0] = '\0';
	CHECK(run_publish(repo, empty_cli, 2, out, sizeof(out), err,
			  sizeof(err), &exit_code) == 0,
	      "run failed");
	CHECK(exit_code != 0, "empty CLI config must fail");
	CHECK(contains(err, "usage"), "stderr: %s", err);
	return 0;
}

static int test_bazel_precedence(const char *root)
{
	char repo[PATH_MAX], runfiles[PATH_MAX], out[8192], err[4096];
	char dir_a[PATH_MAX], dir_b[PATH_MAX], dir_c[PATH_MAX], dir_path[PATH_MAX];
	char link_a[PATH_MAX], link_b[PATH_MAX], link_c[PATH_MAX], link_path[PATH_MAX];
	char log[PATH_MAX], log_content[8192];
	char *no_args[] = { NULL };
	char *cli_args[] = { "--bazel", link_c };
	int exit_code = -1;

	CHECK(reset_env_for_case(root) == 0, "reset env failed");
	CHECK(create_ready_repo(root, "main", "v1.2.3", repo, sizeof(repo)) ==
		      0,
	      "creating repo failed");
	CHECK(setup_single_archive(root, "//release:a\n", "foo.tar.gz",
				   "abc", runfiles, sizeof(runfiles)) == 0,
	      "creating runfiles failed");
	setenv("RUNFILES_DIR", runfiles, 1);
	setenv("BUILD_WORKSPACE_DIRECTORY", repo, 1);

	join_path(dir_a, sizeof(dir_a), root, "bin-a");
	join_path(dir_b, sizeof(dir_b), root, "bin-b");
	join_path(dir_c, sizeof(dir_c), root, "bin-c");
	join_path(dir_path, sizeof(dir_path), root, "bin-path");
	CHECK(make_dir(dir_a) == 0 && make_dir(dir_b) == 0 &&
		      make_dir(dir_c) == 0 && make_dir(dir_path) == 0,
	      "mkdir failed");
	join_path(link_a, sizeof(link_a), dir_a, "bazel");
	join_path(link_b, sizeof(link_b), dir_b, "bazel");
	join_path(link_c, sizeof(link_c), dir_c, "bazel");
	join_path(link_path, sizeof(link_path), dir_path, "bazel");
	CHECK(symlink(fake_bazel_binary, link_a) == 0 &&
		      symlink(fake_bazel_binary, link_b) == 0 &&
		      symlink(fake_bazel_binary, link_c) == 0 &&
		      symlink(fake_bazel_binary, link_path) == 0,
	      "symlink failed: %s", strerror(errno));
	join_path(log, sizeof(log), root, "bazel.log");

	setenv("BAZEL", link_a, 1);
	setenv("BAZEL_COMMAND", link_b, 1);
	CHECK(run_publish(repo, no_args, 0, out, sizeof(out), err, sizeof(err),
			  &exit_code) == 0,
	      "run failed");
	CHECK(exit_code == 0, "exit=%d err=%s", exit_code, err);
	CHECK(read_file(log, log_content, sizeof(log_content)) == 0,
	      "read log failed");
	CHECK(contains(log_content, link_a), "BAZEL should win: %s",
	      log_content);
	CHECK(!contains(log_content, link_b), "BAZEL_COMMAND should lose: %s",
	      log_content);

	unlink(log);
	unsetenv("BAZEL");
	out[0] = '\0';
	err[0] = '\0';
	CHECK(run_publish(repo, no_args, 0, out, sizeof(out), err, sizeof(err),
			  &exit_code) == 0,
	      "run failed");
	CHECK(exit_code == 0, "exit=%d err=%s", exit_code, err);
	CHECK(read_file(log, log_content, sizeof(log_content)) == 0,
	      "read log failed");
	CHECK(contains(log_content, link_b), "BAZEL_COMMAND expected: %s",
	      log_content);

	unlink(log);
	setenv("BAZEL", link_a, 1);
	out[0] = '\0';
	err[0] = '\0';
	CHECK(run_publish(repo, cli_args, 2, out, sizeof(out), err, sizeof(err),
			  &exit_code) == 0,
	      "run failed");
	CHECK(exit_code == 0, "exit=%d err=%s", exit_code, err);
	CHECK(read_file(log, log_content, sizeof(log_content)) == 0,
	      "read log failed");
	CHECK(contains(log_content, link_c), "CLI --bazel expected: %s",
	      log_content);
	CHECK(!contains(log_content, link_a), "env BAZEL should lose: %s",
	      log_content);

	/* default "bazel" via PATH */
	unlink(log);
	unsetenv("BAZEL");
	unsetenv("BAZEL_COMMAND");
	{
		char path_env[PATH_MAX * 2];

		snprintf(path_env, sizeof(path_env), "%s:/usr/bin:/bin",
			 dir_path);
		setenv("PATH", path_env, 1);
	}
	out[0] = '\0';
	err[0] = '\0';
	CHECK(run_publish(repo, no_args, 0, out, sizeof(out), err, sizeof(err),
			  &exit_code) == 0,
	      "run failed");
	CHECK(exit_code == 0, "exit=%d err=%s", exit_code, err);
	CHECK(read_file(log, log_content, sizeof(log_content)) == 0,
	      "read log failed");
	CHECK(contains(log_content, "\tbazel\t"), "default bazel expected: %s",
	      log_content);
	return 0;
}

static int test_naming_and_sha_vectors(const char *root)
{
	char repo[PATH_MAX], runfiles[PATH_MAX], out[16384], err[4096];
	char *args[] = { "--bazel", fake_bazel_binary };
	const char *names[] = {
		"foo.tar.gz", "bar.tar", "baz.tgz", "qux.zip", "README",
		"other.bin",
	};
	const char *contents[] = { "abc", "", "hello\n", "abc", "README", "x" };
	int count = 6;
	int exit_code = -1;

	CHECK(reset_env_for_case(root) == 0, "reset env failed");
	CHECK(create_ready_repo(root, "main", "v1.2.3", repo, sizeof(repo)) ==
		      0,
	      "creating repo failed");
	CHECK(create_dir_runfiles(root, "runfiles", "//release:a\n", names,
				  contents, count, runfiles,
				  sizeof(runfiles)) == 0,
	      "creating runfiles failed");
	setenv("RUNFILES_DIR", runfiles, 1);
	setenv("BUILD_WORKSPACE_DIRECTORY", repo, 1);
	CHECK(run_publish(repo, args, 2, out, sizeof(out), err, sizeof(err),
			  &exit_code) == 0,
	      "run failed");
	CHECK(exit_code == 0, "exit=%d err=%s", exit_code, err);
	CHECK(err[0] == '\0', "stderr = '%s'", err);

	CHECK(contains(out, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855  ") &&
		      contains(out, "bar-v1.2.3.tar\n"),
	      "empty record mismatch: %s", out);
	CHECK(contains(out, "5891b5b522d5df086d0ff0b110fbd9d21bb4fc7163af34d08286a2e846f6be03  ") &&
		      contains(out, "baz-v1.2.3.tgz\n"),
	      "hello record mismatch: %s", out);
	CHECK(contains(out, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad  ") &&
		      contains(out, "foo-v1.2.3.tar.gz\n") &&
		      contains(out, "qux-v1.2.3.zip\n"),
	      "abc record mismatch: %s", out);
	CHECK(contains(out, "other.bin-v1.2.3\n"), "other suffix: %s", out);
	CHECK(contains(out, "README-v1.2.3\n"), "README suffix: %s", out);
	{
		/* Verify every line has the exact "<64 hex>  <path>" format. */
		char *line = out;
		int lines = 0;

		while (*line) {
			char *newline = strchr(line, '\n');
			size_t length = newline ?
						(size_t)(newline - line) :
						strlen(line);
			int ok = length > 66 && line[64] == ' ' &&
				 line[65] == ' ';
			size_t j;

			for (j = 0; ok && j < 64; j++) {
				char ch = line[j];

				if (!((ch >= '0' && ch <= '9') ||
				      (ch >= 'a' && ch <= 'f')))
					ok = 0;
			}
			CHECK(ok, "bad sha line: %.*s", (int)length, line);
			lines++;
			if (!newline)
				break;
			line = newline + 1;
		}
		CHECK(lines == count, "expected %d lines, got %d: %s", count,
		      lines, out);
	}
	return 0;
}

static int test_downloads_overwrite(const char *root)
{
	char repo[PATH_MAX], runfiles[PATH_MAX], out[4096], err[4096];
	char *args[] = { "--bazel", fake_bazel_binary };
	char downloads[PATH_MAX], dest[PATH_MAX], content[64];
	int exit_code = -1;

	CHECK(reset_env_for_case(root) == 0, "reset env failed");
	CHECK(create_ready_repo(root, "main", "v1.2.3", repo, sizeof(repo)) ==
		      0,
	      "creating repo failed");
	CHECK(setup_single_archive(root, "//r:a\n", "foo.tar.gz", "new",
				   runfiles, sizeof(runfiles)) == 0,
	      "creating runfiles failed");
	setenv("RUNFILES_DIR", runfiles, 1);
	setenv("BUILD_WORKSPACE_DIRECTORY", repo, 1);

	join_path(downloads, sizeof(downloads), root, "home/Downloads");
	CHECK(make_dirs(root, "home", "Downloads") == 0,
	      "mkdir Downloads failed");
	join_path(dest, sizeof(dest), downloads, "foo-v1.2.3.tar.gz");
	CHECK(write_file(dest, "old") == 0, "writing old file failed");

	CHECK(run_publish(repo, args, 2, out, sizeof(out), err, sizeof(err),
			  &exit_code) == 0,
	      "run failed");
	CHECK(exit_code == 0, "exit=%d err=%s", exit_code, err);
	CHECK(read_file(dest, content, sizeof(content)) == 0,
	      "reading dest failed");
	CHECK(strcmp(content, "new") == 0, "overwrite failed: '%s'", content);
	CHECK(!contains(out, "old"), "stdout: %s", out);
	{
		DIR *dir = opendir(downloads);
		struct dirent *entry;
		int entries = 0;

		CHECK(dir != NULL, "opendir failed");
		while ((entry = readdir(dir)) != NULL) {
			if (strcmp(entry->d_name, ".") == 0 ||
			    strcmp(entry->d_name, "..") == 0)
				continue;
			CHECK(strstr(entry->d_name, ".tmp.") == NULL,
			      "leftover temp file %s", entry->d_name);
			entries++;
		}
		closedir(dir);
		CHECK(entries == 1, "expected 1 file, got %d", entries);
	}
	return 0;
}

static int test_workspace_resolution(const char *root)
{
	char repo[PATH_MAX], runfiles[PATH_MAX], other[PATH_MAX], out[8192];
	char err[4096], log[PATH_MAX], log_content[8192];
	char *args[] = { "--bazel", fake_bazel_binary };
	char *override_args[] = { "--bazel", fake_bazel_binary, "--workspace",
				  repo };
	int exit_code = -1;

	CHECK(reset_env_for_case(root) == 0, "reset env failed");
	CHECK(create_ready_repo(root, "main", "v1.2.3", repo, sizeof(repo)) ==
		      0,
	      "creating repo failed");
	CHECK(setup_single_archive(root, "//r:a\n", "foo.tar.gz", "abc",
				   runfiles, sizeof(runfiles)) == 0,
	      "creating runfiles failed");
	CHECK(join_path(other, sizeof(other), root, "other") == 0,
	      "path too long");
	CHECK(make_dir(other) == 0, "mkdir other failed");
	setenv("RUNFILES_DIR", runfiles, 1);
	setenv("BUILD_WORKSPACE_DIRECTORY", repo, 1);
	{
		char home[PATH_MAX];

		join_path(home, sizeof(home), root, "home");
		setenv("HOME", home, 1);
	}
	CHECK(run_publish(other, args, 2, out, sizeof(out), err, sizeof(err),
			  &exit_code) == 0,
	      "run failed");
	CHECK(exit_code == 0, "exit=%d err=%s", exit_code, err);
	join_path(log, sizeof(log), root, "bazel.log");
	CHECK(read_file(log, log_content, sizeof(log_content)) == 0,
	      "read log failed");
	CHECK(contains(log_content, repo), "expected workspace cwd: %s",
	      log_content);

	/* --workspace overrides a bogus BUILD_WORKSPACE_DIRECTORY */
	setenv("BUILD_WORKSPACE_DIRECTORY", "/nonexistent-workspace", 1);
	out[0] = '\0';
	err[0] = '\0';
	CHECK(run_publish(other, override_args, 4, out, sizeof(out), err,
			  sizeof(err), &exit_code) == 0,
	      "run failed");
	CHECK(exit_code == 0, "exit=%d err=%s", exit_code, err);
	return 0;
}

static int test_missing_home(const char *root)
{
	char repo[PATH_MAX], runfiles[PATH_MAX], out[4096], err[4096];
	char *args[] = { "--bazel", fake_bazel_binary };
	int exit_code = -1;

	CHECK(reset_env_for_case(root) == 0, "reset env failed");
	CHECK(create_ready_repo(root, "main", "v1.2.3", repo, sizeof(repo)) ==
		      0,
	      "creating repo failed");
	CHECK(setup_single_archive(root, "//r:a\n", "foo.tar.gz", "abc",
				   runfiles, sizeof(runfiles)) == 0,
	      "creating runfiles failed");
	setenv("RUNFILES_DIR", runfiles, 1);
	setenv("BUILD_WORKSPACE_DIRECTORY", repo, 1);
	unsetenv("HOME");
	CHECK(run_publish(repo, args, 2, out, sizeof(out), err, sizeof(err),
			  &exit_code) == 0,
	      "run failed");
	CHECK(exit_code != 0, "exit code = 0, want nonzero");
	CHECK(contains(err, "HOME is not set"), "stderr: %s", err);
	CHECK(out[0] == '\0', "stdout: %s", out);
	return 0;
}

static int test_invalid_args_and_help(const char *root)
{
	char out[4096], err[4096];
	char *help_args[] = { "--help" };
	char *bogus_args[] = { "--bogus" };
	char *branch_missing[] = { "--branch" };
	char *release_missing[] = { "--release-config" };
	char *bazel_missing[] = { "--bazel" };
	char *workspace_missing[] = { "--workspace" };
	char *duplicate[] = { "--branch", "main", "--branch", "main" };
	char *branch_empty[] = { "--branch", "" };
	int exit_code = -1;

	CHECK(reset_env_for_case(root) == 0, "reset env failed");

	CHECK(run_publish(root, help_args, 1, out, sizeof(out), err,
			  sizeof(err), &exit_code) == 0,
	      "run failed");
	CHECK(exit_code == 0, "help exit = %d", exit_code);
	CHECK(contains(out, "usage"), "help stdout: %s", out);
	CHECK(err[0] == '\0', "help stderr: %s", err);

	CHECK(run_publish(root, bogus_args, 1, out, sizeof(out), err,
			  sizeof(err), &exit_code) == 0,
	      "run failed");
	CHECK(exit_code != 0, "bogus exit = 0");
	CHECK(out[0] == '\0', "bogus stdout: %s", out);
	CHECK(contains(err, "usage"), "bogus stderr: %s", err);

	CHECK(run_publish(root, branch_missing, 1, out, sizeof(out), err,
			  sizeof(err), &exit_code) == 0,
	      "run failed");
	CHECK(exit_code != 0, "branch missing exit = 0");
	CHECK(contains(err, "usage"), "stderr: %s", err);

	CHECK(run_publish(root, release_missing, 1, out, sizeof(out), err,
			  sizeof(err), &exit_code) == 0,
	      "run failed");
	CHECK(exit_code != 0, "release missing exit = 0");

	CHECK(run_publish(root, bazel_missing, 1, out, sizeof(out), err,
			  sizeof(err), &exit_code) == 0,
	      "run failed");
	CHECK(exit_code != 0, "bazel missing exit = 0");

	CHECK(run_publish(root, workspace_missing, 1, out, sizeof(out), err,
			  sizeof(err), &exit_code) == 0,
	      "run failed");
	CHECK(exit_code != 0, "workspace missing exit = 0");

	CHECK(run_publish(root, duplicate, 4, out, sizeof(out), err,
			  sizeof(err), &exit_code) == 0,
	      "run failed");
	CHECK(exit_code != 0, "duplicate flag exit = 0");

	CHECK(run_publish(root, branch_empty, 2, out, sizeof(out), err,
			  sizeof(err), &exit_code) == 0,
	      "run failed");
	CHECK(exit_code != 0, "empty branch exit = 0");
	return 0;
}

static int test_executable_adjacent_runfiles_fallback(const char *root)
{
	char repo[PATH_MAX], runfiles[PATH_MAX], bindir[PATH_MAX];
	char binary[PATH_MAX], adjacent[PATH_MAX];
	char out[8192], err[4096];
	char *no_args[] = { NULL };
	int exit_code = -1;
	int in_fd, out_fd;
	char buffer[65536];
	ssize_t count;

	CHECK(reset_env_for_case(root) == 0, "reset env failed");
	CHECK(create_ready_repo(root, "main", "v1.2.3", repo, sizeof(repo)) ==
		      0,
	      "creating repo failed");
	CHECK(setup_single_archive(root, "//r:a\n", "foo.tar.gz", "abc",
				   runfiles, sizeof(runfiles)) == 0,
	      "creating runfiles failed");
	CHECK(join_path(bindir, sizeof(bindir), root, "bin") == 0,
	      "path too long");
	CHECK(make_dir(bindir) == 0, "mkdir bin failed");
	CHECK(join_path(binary, sizeof(binary), bindir, "publish") == 0,
	      "path too long");
	in_fd = open(publish_binary, O_RDONLY);
	CHECK(in_fd >= 0, "open publish failed: %s", strerror(errno));
	out_fd = open(binary, O_WRONLY | O_CREAT | O_TRUNC, 0755);
	CHECK(out_fd >= 0, "create publish copy failed: %s", strerror(errno));
	while ((count = read(in_fd, buffer, sizeof(buffer))) > 0) {
		ssize_t offset = 0;

		while (offset < count) {
			ssize_t written = write(out_fd, buffer + offset,
						(size_t)(count - offset));
			if (written <= 0)
				break;
			offset += written;
		}
	}
	close(in_fd);
	close(out_fd);
	CHECK(chmod(binary, 0755) == 0, "chmod failed");
	/* Move runfiles to <binary>.runfiles */
	{
		char target[PATH_MAX];

		snprintf(target, sizeof(target), "%s.runfiles", binary);
		CHECK(rename(runfiles, target) == 0, "rename runfiles failed");
		strcpy(adjacent, target);
	}
	(void)adjacent;
	clear_publish_env();
	{
		char home[PATH_MAX];
		char log[PATH_MAX];

		join_path(home, sizeof(home), root, "home");
		setenv("HOME", home, 1);
		join_path(log, sizeof(log), root, "bazel.log");
		setenv("FAKE_BAZEL_LOG", log, 1);
	}
	setenv("BAZEL", fake_bazel_binary, 1);
	setenv("BUILD_WORKSPACE_DIRECTORY", repo, 1);
	setenv("PATH", "/nonexistent", 1);

	/* Execute the copied binary directly. */
	{
		int out_pipe[2], err_pipe[2];
		pid_t pid;

		CHECK(pipe(out_pipe) == 0 && pipe(err_pipe) == 0,
		      "pipe failed");
		pid = fork();
		CHECK(pid >= 0, "fork failed");
		if (pid == 0) {
			close(out_pipe[0]);
			close(err_pipe[0]);
			dup2(out_pipe[1], STDOUT_FILENO);
			dup2(err_pipe[1], STDERR_FILENO);
			close(out_pipe[1]);
			close(err_pipe[1]);
			chdir(repo);
			{
				char *argv[] = { binary, NULL };
				execv(binary, argv);
			}
			_exit(127);
		}
		close(out_pipe[1]);
		close(err_pipe[1]);
		read_pipe(out_pipe[0], out, sizeof(out));
		read_pipe(err_pipe[0], err, sizeof(err));
		exit_code = wait_for_child(pid);
	}
	CHECK(exit_code == 0, "fallback exit=%d err=%s", exit_code, err);
	CHECK(contains(out, "foo-v1.2.3.tar.gz"), "stdout: %s", out);
	return 0;
}

/* test_git_lightweight_tag had an intentional failure check above; fix its
 * repo creation helper usage in this wrapper. */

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

static void set_vendored_exec_path(const char *git_binary_path)
{
	char *directory = strdup(git_binary_path);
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

int main(void)
{
	static const struct test_case cases[] = {
		{ "dir_runfiles_success", test_dir_runfiles_success },
		{ "manifest_runfiles_nested_physical",
		  test_manifest_runfiles_nested_physical },
		{ "missing_targets_manifest",
		  test_missing_targets_manifest },
		{ "empty_targets_manifest", test_empty_targets_manifest },
		{ "missing_archives", test_missing_archives },
		{ "duplicate_archive_basenames",
		  test_duplicate_archive_basenames },
		{ "git_dirty_tree", test_git_dirty_tree },
		{ "git_detached_head", test_git_detached_head },
		{ "git_wrong_branch", test_git_wrong_branch },
		{ "git_missing_tag", test_git_missing_tag },
		{ "git_multiple_tags", test_git_multiple_tags },
		{ "git_lightweight_tag", test_git_lightweight_tag },
		{ "git_unsynced_remotes", test_git_unsynced_remotes },
		{ "custom_branch", test_custom_branch },
		{ "freshness_failure_cquery",
		  test_freshness_failure_cquery },
		{ "freshness_failure_build", test_freshness_failure_build },
		{ "release_config_handling",
		  test_release_config_handling },
		{ "bazel_precedence", test_bazel_precedence },
		{ "naming_and_sha_vectors",
		  test_naming_and_sha_vectors },
		{ "downloads_overwrite", test_downloads_overwrite },
		{ "workspace_resolution", test_workspace_resolution },
		{ "missing_home", test_missing_home },
		{ "invalid_args_and_help", test_invalid_args_and_help },
		{ "adjacent_runfiles_fallback",
		  test_executable_adjacent_runfiles_fallback },
	};
	size_t i;
	int failed = 0;
	char *home_root;

	publish_binary = resolve_runfile("PUBLISH_RLOCATION", "core/publish");
	if (!publish_binary) {
		fprintf(stderr, "could not resolve publish binary\n");
		return 1;
	}
	git_binary = resolve_runfile("GIT_RLOCATION", "third_party/git/git");
	if (!git_binary) {
		fprintf(stderr, "could not resolve vendored git binary\n");
		return 1;
	}
	fake_ssh_binary = resolve_runfile("FAKE_SSH_RLOCATION",
					  "third_party/git/provenance_fake_ssh");
	if (!fake_ssh_binary) {
		fprintf(stderr, "could not resolve fake SSH helper\n");
		return 1;
	}
	fake_bazel_binary = resolve_runfile("FAKE_BAZEL_RLOCATION",
					    "core/publish_fake_bazel");
	if (!fake_bazel_binary) {
		fprintf(stderr, "could not resolve fake bazel helper\n");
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
	free(publish_binary);
	free(git_binary);
	free(fake_ssh_binary);
	free(fake_bazel_binary);

	if (failed > 0) {
		fprintf(stderr, "%d test case(s) failed\n", failed);
		return 1;
	}
	printf("All %zu publish test cases passed.\n",
	       sizeof(cases) / sizeof(cases[0]));
	return 0;
}
