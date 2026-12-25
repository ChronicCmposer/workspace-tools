#define _GNU_SOURCE

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define ERROR_BUFFER_SIZE 4096
#define TAG_BUFFER_SIZE 128
#define OID_HEX_SIZE 65
#define BUMP_PATH_MAX 4096

struct command_output {
	int exit_code;
	char *stdout_text;
	char *stderr_text;
};

struct string_list {
	char **items;
	size_t count;
	size_t capacity;
};

static void report(const char *fmt, ...)
{
	va_list args;

	fprintf(stderr, "bump_version: ");
	va_start(args, fmt);
	vfprintf(stderr, fmt, args);
	va_end(args);
	fprintf(stderr, "\n");
}

static int append_bytes(char **buffer, size_t *length, size_t *capacity,
			const char *data, size_t size)
{
	if (*length + size + 1 > *capacity) {
		size_t next = *capacity ? *capacity : 256;

		while (next < *length + size + 1)
			next *= 2;
		{
			char *grown = realloc(*buffer, next);

			if (!grown)
				return -1;
			*buffer = grown;
			*capacity = next;
		}
	}
	memcpy(*buffer + *length, data, size);
	*length += size;
	(*buffer)[*length] = '\0';
	return 0;
}

static void output_free(struct command_output *output)
{
	free(output->stdout_text);
	free(output->stderr_text);
	memset(output, 0, sizeof(*output));
}

static int run_command(const char *program, char *const argv[],
		       struct command_output *output)
{
	int stdout_pipe[2];
	int stderr_pipe[2];
	struct pollfd fds[2];
	int open_count = 2;
	size_t stdout_length = 0;
	size_t stdout_capacity = 0;
	size_t stderr_length = 0;
	size_t stderr_capacity = 0;
	int status;
	pid_t pid;

	memset(output, 0, sizeof(*output));
	if (pipe(stdout_pipe) != 0)
		return -1;
	if (pipe(stderr_pipe) != 0) {
		close(stdout_pipe[0]);
		close(stdout_pipe[1]);
		return -1;
	}
	pid = fork();
	if (pid < 0) {
		close(stdout_pipe[0]);
		close(stdout_pipe[1]);
		close(stderr_pipe[0]);
		close(stderr_pipe[1]);
		return -1;
	}
	if (pid == 0) {
		close(stdout_pipe[0]);
		close(stderr_pipe[0]);
		if (dup2(stdout_pipe[1], STDOUT_FILENO) < 0 ||
		    dup2(stderr_pipe[1], STDERR_FILENO) < 0)
			_exit(127);
		close(stdout_pipe[1]);
		close(stderr_pipe[1]);
		execvp(program, argv);
		_exit(127);
	}

	close(stdout_pipe[1]);
	close(stderr_pipe[1]);
	fds[0].fd = stdout_pipe[0];
	fds[0].events = POLLIN;
	fds[1].fd = stderr_pipe[0];
	fds[1].events = POLLIN;

	while (open_count > 0) {
		int ready = poll(fds, 2, -1);
		int index;

		if (ready < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		for (index = 0; index < 2; index++) {
			char buffer[4096];
			ssize_t count;

			if (fds[index].fd < 0 || fds[index].revents == 0)
				continue;
			count = read(fds[index].fd, buffer, sizeof(buffer));
			if (count > 0) {
				if (index == 0) {
					if (append_bytes(&output->stdout_text,
							 &stdout_length,
							 &stdout_capacity,
							 buffer, (size_t)count) != 0)
						goto fail;
				} else {
					if (append_bytes(&output->stderr_text,
							 &stderr_length,
							 &stderr_capacity,
							 buffer, (size_t)count) != 0)
						goto fail;
				}
			} else if (count == 0 ||
				   (errno != EINTR && errno != EAGAIN)) {
				close(fds[index].fd);
				fds[index].fd = -1;
				open_count--;
			}
		}
	}

	for (;;) {
		if (waitpid(pid, &status, 0) >= 0)
			break;
		if (errno != EINTR)
			goto fail;
	}
	if (!output->stdout_text &&
	    append_bytes(&output->stdout_text, &stdout_length,
			 &stdout_capacity, "", 0) != 0)
		goto fail;
	if (!output->stderr_text &&
	    append_bytes(&output->stderr_text, &stderr_length,
			 &stderr_capacity, "", 0) != 0)
		goto fail;
	if (WIFEXITED(status))
		output->exit_code = WEXITSTATUS(status);
	else
		output->exit_code = -1;
	return 0;

fail:
	if (fds[0].fd >= 0)
		close(fds[0].fd);
	if (fds[1].fd >= 0)
		close(fds[1].fd);
	while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
		;
	output_free(output);
	return -1;
}

static void trim_line(char *text)
{
	size_t length;

	if (!text)
		return;
	length = strlen(text);
	while (length > 0 &&
	       (text[length - 1] == '\n' || text[length - 1] == '\r' ||
		text[length - 1] == ' ' || text[length - 1] == '\t'))
		text[--length] = '\0';
}

static int run_git(const char *git, char *const argv[],
		   struct command_output *output)
{
	if (run_command(git, argv, output) != 0) {
		report("failed to execute git");
		return -1;
	}
	return 0;
}

static void report_git_failure(const char *prefix,
			       const struct command_output *output)
{
	char *detail = output->stderr_text ? output->stderr_text : "";

	trim_line(detail);
	if (*detail)
		report("%s: %s", prefix, detail);
	else
		report("%s (exit status %d)", prefix, output->exit_code);
}

static int string_list_push(struct string_list *list, const char *value)
{
	if (list->count == list->capacity) {
		size_t next = list->capacity ? list->capacity * 2 : 8;
		char **grown = realloc(list->items, next * sizeof(*grown));

		if (!grown)
			return -1;
		list->items = grown;
		list->capacity = next;
	}
	list->items[list->count] = strdup(value);
	if (!list->items[list->count])
		return -1;
	list->count++;
	return 0;
}

static void string_list_free(struct string_list *list)
{
	size_t index;

	for (index = 0; index < list->count; index++)
		free(list->items[index]);
	free(list->items);
	memset(list, 0, sizeof(*list));
}

static int collect_lines(const char *text, struct string_list *lines)
{
	const char *cursor = text;

	while (cursor && *cursor) {
		const char *newline = strchr(cursor, '\n');
		size_t length = newline ? (size_t)(newline - cursor) :
					  strlen(cursor);
		char line[BUMP_PATH_MAX];

		if (length >= sizeof(line))
			return -1;
		memcpy(line, cursor, length);
		line[length] = '\0';
		trim_line(line);
		if (*line) {
			if (string_list_push(lines, line) != 0)
				return -1;
		}
		if (!newline)
			break;
		cursor = newline + 1;
	}
	return 0;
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

int main(int argc, char **argv)
{
	const char *workspace = getenv("BUILD_WORKSPACE_DIRECTORY");
	const char *git = getenv("BUMP_VERSION_GIT");
	const char *level;
	struct command_output output;
	struct command_output tag_output;
	struct string_list remotes;
	struct string_list tags;
	char old_tag[TAG_BUFFER_SIZE];
	char new_tag[TAG_BUFFER_SIZE];
	char message[TAG_BUFFER_SIZE + 64];
	char local_head[OID_HEX_SIZE];
	unsigned long long major;
	unsigned long long minor;
	unsigned long long patch;
	char *git_status_argv[] = { "git", "status", "--porcelain", NULL };
	char *git_branch_argv[] = { "git", "symbolic-ref", "--quiet",
				    "--short", "HEAD", NULL };
	char *git_remote_argv[] = { "git", "remote", NULL };
	char *git_head_argv[] = { "git", "rev-parse", "HEAD", NULL };
	char *git_tag_list_argv[] = { "git", "tag", "--list",
				      "v[0-9]*.[0-9]*.[0-9]*",
				      "--sort=-v:refname", NULL };
	size_t index;
	int failures = 0;

	if (argc != 2) {
		fprintf(stderr, "usage: %s major|minor|patch\n",
			argv[0]);
		return 1;
	}
	level = argv[1];
	if (!git || !*git)
		git = "git";
	memset(&output, 0, sizeof(output));
	memset(&tag_output, 0, sizeof(tag_output));
	memset(&remotes, 0, sizeof(remotes));
	memset(&tags, 0, sizeof(tags));
	old_tag[0] = '\0';
	new_tag[0] = '\0';
	local_head[0] = '\0';

	if (workspace && *workspace && chdir(workspace) != 0) {
		report("cannot change to BUILD_WORKSPACE_DIRECTORY '%s': %s",
		       workspace, strerror(errno));
		return 1;
	}
	if (strcmp(level, "major") != 0 && strcmp(level, "minor") != 0 &&
	    strcmp(level, "patch") != 0) {
		fprintf(stderr, "usage: %s major|minor|patch\n",
			argv[0]);
		return 1;
	}

	if (run_git(git, git_status_argv, &output) != 0)
		return 1;
	if (output.exit_code != 0) {
		report_git_failure("cannot inspect working tree", &output);
		output_free(&output);
		return 1;
	}
	trim_line(output.stdout_text);
	if (output.stdout_text && *output.stdout_text) {
		report("uncommitted changes — commit or stash them first");
		output_free(&output);
		return 1;
	}
	output_free(&output);

	if (run_git(git, git_branch_argv, &output) != 0)
		return 1;
	if (output.exit_code != 0) {
		report("must be on branch 'dev' to bump versions");
		output_free(&output);
		return 1;
	}
	trim_line(output.stdout_text);
	if (!output.stdout_text || strcmp(output.stdout_text, "dev") != 0) {
		report("must be on branch 'dev' to bump versions (currently on '%s')",
		       output.stdout_text ? output.stdout_text : "");
		output_free(&output);
		return 1;
	}
	output_free(&output);

	if (run_git(git, git_head_argv, &output) != 0)
		return 1;
	if (output.exit_code != 0) {
		report_git_failure("cannot resolve HEAD", &output);
		output_free(&output);
		return 1;
	}
	trim_line(output.stdout_text);
	if (!output.stdout_text || strlen(output.stdout_text) >= sizeof(local_head)) {
		report("unexpected HEAD object ID");
		output_free(&output);
		return 1;
	}
	strcpy(local_head, output.stdout_text);
	output_free(&output);

	if (run_git(git, git_remote_argv, &output) != 0)
		return 1;
	if (output.exit_code != 0) {
		report_git_failure("cannot list configured remotes", &output);
		output_free(&output);
		return 1;
	}
	if (collect_lines(output.stdout_text, &remotes) != 0) {
		report("out of memory");
		output_free(&output);
		string_list_free(&remotes);
		return 1;
	}
	output_free(&output);
	if (remotes.count == 0) {
		report("no configured remotes; expected at least one");
		string_list_free(&remotes);
		return 1;
	}

	for (index = 0; index < remotes.count; index++) {
		const char *remote = remotes.items[index];
		char *ls_remote_argv[] = { "git", "ls-remote", "--refs",
					   (char *)remote,
					   "refs/heads/dev", NULL };
		char *line;
		char remote_head[OID_HEX_SIZE];

		if (run_git(git, ls_remote_argv, &output) != 0) {
			string_list_free(&remotes);
			return 1;
		}
		if (output.exit_code != 0) {
			report_git_failure("cannot query remote branch", &output);
			output_free(&output);
			string_list_free(&remotes);
			return 1;
		}
		line = output.stdout_text ? output.stdout_text : "";
		trim_line(line);
		if (*line == '\0') {
			report("remote '%s': missing branch 'dev'", remote);
			output_free(&output);
			string_list_free(&remotes);
			return 1;
		}
		{
			size_t length = 0;

			while (line[length] && !isspace((unsigned char)line[length]) &&
			       length + 1 < sizeof(remote_head)) {
				remote_head[length] = line[length];
				length++;
			}
			remote_head[length] = '\0';
		}
		if (strcmp(remote_head, local_head) != 0) {
			report("remote '%s': branch 'dev' is at %s; local HEAD is %s",
			       remote, remote_head, local_head);
			output_free(&output);
			string_list_free(&remotes);
			return 1;
		}
		output_free(&output);
	}

	if (run_git(git, git_tag_list_argv, &tag_output) != 0) {
		string_list_free(&remotes);
		return 1;
	}
	if (tag_output.exit_code != 0) {
		report_git_failure("cannot list version tags", &tag_output);
		output_free(&tag_output);
		string_list_free(&remotes);
		return 1;
	}
	{
		char *line = tag_output.stdout_text ? tag_output.stdout_text : "";
		char *newline;

		trim_line(line);
		newline = strchr(line, '\n');
		if (newline)
			*newline = '\0';
		trim_line(line);
		if (*line == '\0') {
			report("no tag found to bump from — create the first one manually");
			output_free(&tag_output);
			string_list_free(&remotes);
			return 1;
		}
		if (strlen(line) >= sizeof(old_tag)) {
			report("latest tag name is too long");
			output_free(&tag_output);
			string_list_free(&remotes);
			return 1;
		}
		strcpy(old_tag, line);
	}
	output_free(&tag_output);

	if (parse_version(old_tag, &major, &minor, &patch) != 0) {
		report("latest tag '%s' isn't a plain vMAJOR.MINOR.PATCH tag — bump it manually",
		       old_tag);
		string_list_free(&remotes);
		return 1;
	}
	if (strcmp(level, "major") == 0) {
		if (major == ULLONG_MAX) {
			report("version overflow");
			string_list_free(&remotes);
			return 1;
		}
		major++;
		minor = 0;
		patch = 0;
	} else if (strcmp(level, "minor") == 0) {
		if (minor == ULLONG_MAX) {
			report("version overflow");
			string_list_free(&remotes);
			return 1;
		}
		minor++;
		patch = 0;
	} else {
		if (patch == ULLONG_MAX) {
			report("version overflow");
			string_list_free(&remotes);
			return 1;
		}
		patch++;
	}
	if (snprintf(new_tag, sizeof(new_tag), "v%llu.%llu.%llu",
		     major, minor, patch) >= (int)sizeof(new_tag)) {
		report("new tag name is too long");
		string_list_free(&remotes);
		return 1;
	}

	{
		char *ancestor_argv[] = { "git", "merge-base", "--is-ancestor",
					  old_tag, "HEAD", NULL };
		int on_dev_line;

		output_free(&output);
		if (run_git(git, ancestor_argv, &output) != 0) {
			string_list_free(&remotes);
			return 1;
		}
		on_dev_line = output.exit_code == 0;
		output_free(&output);
		if (!on_dev_line) {
			char *branch_argv[] = { "git", "branch", "-r",
						"--contains", old_tag, NULL };
			struct string_list branches;
			int on_release_line = 0;

			memset(&branches, 0, sizeof(branches));
			if (run_git(git, branch_argv, &output) != 0) {
				string_list_free(&remotes);
				return 1;
			}
			if (output.exit_code == 0 &&
			    collect_lines(output.stdout_text, &branches) == 0) {
				size_t branch_index;

				for (branch_index = 0;
				     branch_index < branches.count;
				     branch_index++) {
					if (strstr(branches.items[branch_index],
						   "/release/")) {
						on_release_line = 1;
						break;
					}
				}
			}
			string_list_free(&branches);
			output_free(&output);
			if (!on_release_line) {
				report("latest tag '%s' is not on the origin/dev or origin/release/* line — refusing to fork a release line off an arbitrary branch",
				       old_tag);
				string_list_free(&remotes);
				return 1;
			}
		}
	}

	{
		char tag_ref[BUMP_PATH_MAX];
		char *verify_argv[5];

		if (snprintf(tag_ref, sizeof(tag_ref), "refs/tags/%s",
			     new_tag) >= (int)sizeof(tag_ref)) {
			report("new tag name is too long");
			string_list_free(&remotes);
			return 1;
		}
		verify_argv[0] = "git";
		verify_argv[1] = "rev-parse";
		verify_argv[2] = "--verify";
		verify_argv[3] = "--quiet";
		verify_argv[4] = tag_ref;
		{
			char *verify_argv_null[] = { verify_argv[0],
						     verify_argv[1],
						     verify_argv[2],
						     verify_argv[3],
						     verify_argv[4], NULL };
			int verify_exit;

			if (run_git(git, verify_argv_null, &output) != 0) {
				string_list_free(&remotes);
				return 1;
			}
			verify_exit = output.exit_code;
			output_free(&output);
			if (verify_exit == 0) {
				report("tag '%s' already exists", new_tag);
				string_list_free(&remotes);
				return 1;
			}
		}
	}

	snprintf(message, sizeof(message), "strimserver %s", new_tag);
	{
		char *tag_argv[] = { "git", "tag", "-a", new_tag, "-m",
				     message, NULL };
		char *tag_failure = NULL;

		if (run_git(git, tag_argv, &output) != 0) {
			string_list_free(&remotes);
			return 1;
		}
		if (output.exit_code != 0) {
			tag_failure = strdup(output.stderr_text ?
					     output.stderr_text : "");
			output_free(&output);
			if (tag_failure)
				trim_line(tag_failure);
			report("cannot create tagged commit: %s",
			       tag_failure && *tag_failure ? tag_failure :
			       "git tag failed");
			free(tag_failure);
			string_list_free(&remotes);
			return 1;
		}
		output_free(&output);
	}

	printf("bumping %s -> %s (%s)\n", old_tag, new_tag, level);
	for (index = 0; index < remotes.count; index++) {
		const char *remote = remotes.items[index];
		char refspec[TAG_BUFFER_SIZE * 2 + 32];
		char *push_argv[] = { "git", "push", (char *)remote,
				      refspec, NULL };

		snprintf(refspec, sizeof(refspec), "refs/tags/%s:refs/tags/%s",
			 new_tag, new_tag);
		if (run_git(git, push_argv, &output) != 0) {
			failures++;
			continue;
		}
		if (output.exit_code != 0) {
			report_git_failure("cannot push tag to remote", &output);
			failures++;
		} else {
			printf("pushed %s to %s\n", new_tag, remote);
		}
		output_free(&output);
	}
	string_list_free(&remotes);
	if (failures > 0) {
		report("tagged %s locally but failed to push to %d remote(s)",
		       new_tag, failures);
		return 1;
	}
	printf("tagged and pushed %s\n", new_tag);
	return 0;
}
