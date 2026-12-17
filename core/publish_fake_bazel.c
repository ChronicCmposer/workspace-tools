/*
 * Test helper standing in for Bazel in publish tests. Logs each invocation
 * (cwd followed by argv, tab-separated) to FAKE_BAZEL_LOG when set, then
 * exits with FAKE_BAZEL_CQUERY_EXIT / FAKE_BAZEL_BUILD_EXIT (default 0).
 */
#define _POSIX_C_SOURCE 200809L

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	const char *log_path = getenv("FAKE_BAZEL_LOG");
	const char *subcommand = argc > 1 ? argv[1] : "";
	const char *exit_env = NULL;
	int exit_code = 0;
	char cwd[PATH_MAX];
	int index;

	if (log_path && log_path[0]) {
		FILE *log = fopen(log_path, "ab");

		if (log) {
			if (!getcwd(cwd, sizeof(cwd)))
				cwd[0] = '\0';
			fprintf(log, "%s", cwd);
			for (index = 0; index < argc; index++)
				fprintf(log, "\t%s", argv[index]);
			fprintf(log, "\n");
			fclose(log);
		}
	}
	if (strcmp(subcommand, "cquery") == 0)
		exit_env = getenv("FAKE_BAZEL_CQUERY_EXIT");
	else if (strcmp(subcommand, "build") == 0)
		exit_env = getenv("FAKE_BAZEL_BUILD_EXIT");
	if (!exit_env)
		exit_env = getenv("FAKE_BAZEL_EXIT");
	if (exit_env && exit_env[0])
		exit_code = atoi(exit_env);
	return exit_code;
}
