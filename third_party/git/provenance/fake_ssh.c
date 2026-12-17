
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const char *const upload_service = "git-upload-pack";
static const char *const receive_service = "git-receive-pack";

static int append_char(char *out, size_t size, size_t *length, char ch)
{
	if (*length + 1 >= size)
		return -1;
	out[(*length)++] = ch;
	out[*length] = '\0';
	return 0;
}


static int extract_path(const char *command, char *path, size_t path_size,
			const char **service)
{
	const char *cursor;
	const char *start;
	size_t length = 0;

	start = strstr(command, upload_service);
	if (start) {
		*service = "upload-pack";
		cursor = start + strlen(upload_service);
	} else {
		start = strstr(command, receive_service);
		if (!start)
			return -1;
		*service = "receive-pack";
		cursor = start + strlen(receive_service);
	}

	while (*cursor == ' ')
		cursor++;

	path[0] = '\0';
	while (*cursor && *cursor != ' ') {
		char ch = *cursor;

		if (ch == '\\' && cursor[1]) {
			cursor++;
			ch = *cursor;
		} else if (ch == '\'') {
			cursor++;
			while (*cursor && *cursor != '\'') {
				if (append_char(path, path_size, &length,
						*cursor++) < 0)
					return -1;
			}
			if (*cursor == '\'')
				cursor++;
			continue;
		} else if (ch == '"') {
			cursor++;
			while (*cursor && *cursor != '"') {
				if (*cursor == '\\' && cursor[1])
					cursor++;
				if (append_char(path, path_size, &length,
						*cursor++) < 0)
					return -1;
			}
			if (*cursor == '"')
				cursor++;
			continue;
		}

		if (append_char(path, path_size, &length, ch) < 0)
			return -1;
		cursor++;
	}

	return length > 0 ? 0 : -1;
}

int main(int argc, char **argv)
{
	char remote_command[PATH_MAX];
	char path[PATH_MAX];
	const char *service;
	const char *git_binary;
	char *exec_argv[4];
	size_t used = 0;
	int index = 1;

	git_binary = getenv("PROVENANCE_FAKE_SSH_GIT");
	if (!git_binary || !*git_binary) {
		fprintf(stderr,
			"fake_ssh: PROVENANCE_FAKE_SSH_GIT is not set\n");
		return 127;
	}


	while (index < argc) {
		const char *arg = argv[index];

		if (strcmp(arg, "-G") == 0)
			return 0;

		if (arg[0] == '-' && arg[1] != '\0') {
			size_t arg_len = strlen(arg);


			if (arg_len == 2 &&
			    strchr("opliFJLRDWbcEeImOQS", arg[1])) {
				index += 2;
				continue;
			}
			index++;
			continue;
		}


		index++;
		break;
	}

	if (index >= argc) {
		fprintf(stderr, "fake_ssh: missing remote command\n");
		return 255;
	}

	remote_command[0] = '\0';
	while (index < argc) {
		size_t arg_len = strlen(argv[index]);

		if (used + arg_len + 2 > sizeof(remote_command)) {
			fprintf(stderr, "fake_ssh: remote command too long\n");
			return 255;
		}
		if (used > 0)
			remote_command[used++] = ' ';
		memcpy(remote_command + used, argv[index], arg_len + 1);
		used += arg_len;
		index++;
	}

	if (extract_path(remote_command, path, sizeof(path), &service) < 0) {
		fprintf(stderr,
			"fake_ssh: cannot parse remote command '%s'\n",
			remote_command);
		return 255;
	}

	exec_argv[0] = (char *)git_binary;
	exec_argv[1] = (char *)service;
	exec_argv[2] = path;
	exec_argv[3] = NULL;

	execv(git_binary, exec_argv);
	fprintf(stderr, "fake_ssh: cannot execute '%s': %s\n", git_binary,
		strerror(errno));
	return 127;
}
