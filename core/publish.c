/*
 * publish: copy validated release archives from Bazel runfiles to
 * $HOME/Downloads with a version suffix and print sha256sum-compatible lines.
 *
 * CLI contract:
 *   publish [--branch <name>] [--release-config <name>]
 *           [--bazel <executable>] [--workspace <dir>] [--help]
 *
 * Defaults / environment:
 *   --branch          main (must match the attached current branch)
 *   --release-config  BAZEL_RELEASE_CONFIG (default "release"; empty fails)
 *   --bazel           BAZEL, then BAZEL_COMMAND (default "bazel")
 *   --workspace       BUILD_WORKSPACE_DIRECTORY, else current directory
 *
 * Runfiles contract:
 *   publish/targets.txt   archive target labels, one per line (required)
 *   releases/<filename>   archive files (root symlinks created by rules/publish.bzl)
 *
 * Freshness check:
 *   Run from the workspace root:
 *     <bazel> cquery --output=files --config=<release-config> <targets...>
 *     <bazel> build --check_up_to_date --config=<release-config> <targets...>
 *
 * Output: one line per copied file, "<sha256>  <destination-path>".
 *
 * Destination naming: insert "-<validated tag>" before known archive suffixes
 * (.tar.gz, .tgz, .tar, .zip). For any other name (including no suffix, e.g.
 * README), append "-<validated tag>" at the end (e.g. README-v1.2.3).
 */
#define _GNU_SOURCE

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "provenance.h"

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#define DEFAULT_BRANCH "main"
#define DEFAULT_RELEASE_CONFIG "release"
#define DEFAULT_BAZEL "bazel"
#define RELEASES_PREFIX "releases"
#define TARGETS_RELATIVE "publish/targets.txt"
#define ERROR_BUFFER_SIZE 4096
#define TAG_BUFFER_SIZE 1024

struct options {
	const char *branch;
	const char *release_config;
	const char *bazel;
	const char *workspace;
};

struct string_list {
	char **items;
	size_t count;
	size_t capacity;
};

struct manifest_mapping {
	char *logical;
	char *physical;
};

struct runfiles_view {
	int use_manifest;
	char *root_dir;
	struct manifest_mapping *mappings;
	size_t mapping_count;
	size_t mapping_capacity;
};

struct archive_entry {
	char *name;         /* logical basename, used for destination naming */
	char *source_path;  /* physical path of the archive file */
};

struct archive_list {
	struct archive_entry *items;
	size_t count;
	size_t capacity;
};

static void report(const char *format, ...)
{
	va_list args;

	fprintf(stderr, "publish: ");
	va_start(args, format);
	vfprintf(stderr, format, args);
	va_end(args);
	fprintf(stderr, "\n");
}

static int print_usage(FILE *stream, const char *program)
{
	fprintf(stream,
		"usage: %s [--branch <name>] [--release-config <name>] "
		"[--bazel <executable>] [--workspace <dir>] [--help]\n",
		program);
	return 0;
}

static int parse_args(int argc, char **argv, struct options *options,
		      int *show_help)
{
	int saw_branch = 0;
	int saw_release_config = 0;
	int saw_bazel = 0;
	int saw_workspace = 0;
	int index;

	*show_help = 0;
	memset(options, 0, sizeof(*options));

	for (index = 1; index < argc; index++) {
		const char *arg = argv[index];

		if (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0) {
			*show_help = 1;
			return 0;
		}
		if (strcmp(arg, "--branch") == 0) {
			if (saw_branch || index + 1 >= argc ||
			    argv[index + 1][0] == '\0')
				return -1;
			options->branch = argv[++index];
			saw_branch = 1;
			continue;
		}
		if (strcmp(arg, "--release-config") == 0) {
			if (saw_release_config || index + 1 >= argc ||
			    argv[index + 1][0] == '\0')
				return -1;
			options->release_config = argv[++index];
			saw_release_config = 1;
			continue;
		}
		if (strcmp(arg, "--bazel") == 0) {
			if (saw_bazel || index + 1 >= argc ||
			    argv[index + 1][0] == '\0')
				return -1;
			options->bazel = argv[++index];
			saw_bazel = 1;
			continue;
		}
		if (strcmp(arg, "--workspace") == 0) {
			if (saw_workspace || index + 1 >= argc ||
			    argv[index + 1][0] == '\0')
				return -1;
			options->workspace = argv[++index];
			saw_workspace = 1;
			continue;
		}
		return -1;
	}
	return 0;
}

static void string_list_free(struct string_list *list)
{
	size_t i;

	for (i = 0; i < list->count; i++)
		free(list->items[i]);
	free(list->items);
	memset(list, 0, sizeof(*list));
}

static int string_list_push(struct string_list *list, const char *value)
{
	char *copy;

	if (list->count == list->capacity) {
		size_t next_capacity = list->capacity == 0 ? 8 :
				       list->capacity * 2;
		char **next = realloc(list->items,
				      next_capacity * sizeof(*next));

		if (!next)
			return -1;
		list->items = next;
		list->capacity = next_capacity;
	}
	copy = strdup(value);
	if (!copy)
		return -1;
	list->items[list->count++] = copy;
	return 0;
}

static void archive_list_free(struct archive_list *list)
{
	size_t i;

	for (i = 0; i < list->count; i++) {
		free(list->items[i].name);
		free(list->items[i].source_path);
	}
	free(list->items);
	memset(list, 0, sizeof(*list));
}

static int archive_list_push(struct archive_list *list, const char *name,
			     const char *source_path)
{
	struct archive_entry *entry;

	if (list->count == list->capacity) {
		size_t next_capacity = list->capacity == 0 ? 8 :
				       list->capacity * 2;
		struct archive_entry *next = realloc(
			list->items, next_capacity * sizeof(*next));

		if (!next)
			return -1;
		list->items = next;
		list->capacity = next_capacity;
	}
	entry = &list->items[list->count];
	entry->name = strdup(name);
	entry->source_path = strdup(source_path);
	if (!entry->name || !entry->source_path) {
		free(entry->name);
		free(entry->source_path);
		return -1;
	}
	list->count++;
	return 0;
}

static int join_path(char *out, size_t out_size, const char *parent,
		     const char *child)
{
	int written = snprintf(out, out_size, "%s/%s", parent, child);

	return written >= 0 && (size_t)written < out_size ? 0 : -1;
}

static int is_regular_file(const char *path)
{
	struct stat info;

	return stat(path, &info) == 0 && S_ISREG(info.st_mode);
}

static int is_directory(const char *path)
{
	struct stat info;

	return stat(path, &info) == 0 && S_ISDIR(info.st_mode);
}

/* ------------------------------------------------------------------ */
/* SHA-256 (self-contained, FIPS 180-4)                               */
/* ------------------------------------------------------------------ */

struct sha256_context {
	uint32_t state[8];
	uint64_t bit_length;
	uint8_t buffer[64];
	size_t buffer_length;
};

static const uint32_t sha256_k[64] = {
	0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5,
	0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
	0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
	0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
	0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
	0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
	0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
	0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
	0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
	0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
	0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3,
	0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
	0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5,
	0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
	0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
	0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

static uint32_t rotate_right(uint32_t value, unsigned int bits)
{
	return (value >> bits) | (value << (32 - bits));
}

static void sha256_transform(struct sha256_context *ctx,
			     const uint8_t block[64])
{
	uint32_t w[64];
	uint32_t a, b, c, d, e, f, g, h;
	unsigned int i;

	for (i = 0; i < 16; i++) {
		w[i] = ((uint32_t)block[i * 4] << 24) |
		       ((uint32_t)block[i * 4 + 1] << 16) |
		       ((uint32_t)block[i * 4 + 2] << 8) |
		       ((uint32_t)block[i * 4 + 3]);
	}
	for (i = 16; i < 64; i++) {
		uint32_t s0 = rotate_right(w[i - 15], 7) ^
			      rotate_right(w[i - 15], 18) ^
			      (w[i - 15] >> 3);
		uint32_t s1 = rotate_right(w[i - 2], 17) ^
			      rotate_right(w[i - 2], 19) ^
			      (w[i - 2] >> 10);

		w[i] = w[i - 16] + s0 + w[i - 7] + s1;
	}

	a = ctx->state[0];
	b = ctx->state[1];
	c = ctx->state[2];
	d = ctx->state[3];
	e = ctx->state[4];
	f = ctx->state[5];
	g = ctx->state[6];
	h = ctx->state[7];

	for (i = 0; i < 64; i++) {
		uint32_t s1 = rotate_right(e, 6) ^ rotate_right(e, 11) ^
			      rotate_right(e, 25);
		uint32_t ch = (e & f) ^ ((~e) & g);
		uint32_t temp1 = h + s1 + ch + sha256_k[i] + w[i];
		uint32_t s0 = rotate_right(a, 2) ^ rotate_right(a, 13) ^
			      rotate_right(a, 22);
		uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
		uint32_t temp2 = s0 + maj;

		h = g;
		g = f;
		f = e;
		e = d + temp1;
		d = c;
		c = b;
		b = a;
		a = temp1 + temp2;
	}

	ctx->state[0] += a;
	ctx->state[1] += b;
	ctx->state[2] += c;
	ctx->state[3] += d;
	ctx->state[4] += e;
	ctx->state[5] += f;
	ctx->state[6] += g;
	ctx->state[7] += h;
}

static void sha256_init(struct sha256_context *ctx)
{
	ctx->state[0] = 0x6a09e667;
	ctx->state[1] = 0xbb67ae85;
	ctx->state[2] = 0x3c6ef372;
	ctx->state[3] = 0xa54ff53a;
	ctx->state[4] = 0x510e527f;
	ctx->state[5] = 0x9b05688c;
	ctx->state[6] = 0x1f83d9ab;
	ctx->state[7] = 0x5be0cd19;
	ctx->bit_length = 0;
	ctx->buffer_length = 0;
}

static void sha256_update(struct sha256_context *ctx, const uint8_t *data,
			  size_t length)
{
	ctx->bit_length += (uint64_t)length * 8;
	while (length > 0) {
		size_t space = 64 - ctx->buffer_length;
		size_t take = length < space ? length : space;

		memcpy(ctx->buffer + ctx->buffer_length, data, take);
		ctx->buffer_length += take;
		data += take;
		length -= take;
		if (ctx->buffer_length == 64) {
			sha256_transform(ctx, ctx->buffer);
			ctx->buffer_length = 0;
		}
	}
}

static void sha256_final(struct sha256_context *ctx, uint8_t digest[32])
{
	uint64_t bit_length = ctx->bit_length;
	uint8_t padding = 0x80;
	uint8_t length_bytes[8];
	size_t i;

	sha256_update(ctx, &padding, 1);
	ctx->bit_length = bit_length; /* update() counted the padding byte */
	while (ctx->buffer_length != 56) {
		uint8_t zero = 0;

		sha256_update(ctx, &zero, 1);
		ctx->bit_length = bit_length;
	}
	for (i = 0; i < 8; i++)
		length_bytes[i] = (uint8_t)(bit_length >> (56 - i * 8));
	sha256_update(ctx, length_bytes, sizeof(length_bytes));
	for (i = 0; i < 8; i++) {
		digest[i * 4] = (uint8_t)(ctx->state[i] >> 24);
		digest[i * 4 + 1] = (uint8_t)(ctx->state[i] >> 16);
		digest[i * 4 + 2] = (uint8_t)(ctx->state[i] >> 8);
		digest[i * 4 + 3] = (uint8_t)(ctx->state[i]);
	}
}

static int sha256_file_hex(const char *path, char out[65], char *error,
			   size_t error_size)
{
	struct sha256_context ctx;
	unsigned char buffer[65536];
	unsigned char digest[32];
	int fd = open(path, O_RDONLY);
	ssize_t count;
	size_t i;

	if (fd < 0) {
		snprintf(error, error_size, "cannot open '%s' for hashing: %s",
			 path, strerror(errno));
		return -1;
	}
	sha256_init(&ctx);
	while ((count = read(fd, buffer, sizeof(buffer))) > 0)
		sha256_update(&ctx, buffer, (size_t)count);
	if (count < 0) {
		snprintf(error, error_size, "cannot read '%s' for hashing: %s",
			 path, strerror(errno));
		close(fd);
		return -1;
	}
	if (close(fd) != 0) {
		snprintf(error, error_size, "cannot close '%s': %s", path,
			 strerror(errno));
		return -1;
	}
	sha256_final(&ctx, digest);
	for (i = 0; i < 32; i++)
		snprintf(out + i * 2, 3, "%02x", digest[i]);
	out[64] = '\0';
	return 0;
}

/* ------------------------------------------------------------------ */
/* Runfiles handling                                                   */
/* ------------------------------------------------------------------ */

static void runfiles_view_free(struct runfiles_view *view)
{
	size_t i;

	for (i = 0; i < view->mapping_count; i++) {
		free(view->mappings[i].logical);
		free(view->mappings[i].physical);
	}
	free(view->mappings);
	free(view->root_dir);
	memset(view, 0, sizeof(*view));
}

static int decode_manifest_field(const char *source, size_t length, char *out,
				 size_t out_size)
{
	size_t input = 0;
	size_t output = 0;

	while (input < length) {
		char ch = source[input++];

		if (ch == '\\' && input < length) {
			char escaped = source[input++];

			if (escaped == 's')
				ch = ' ';
			else if (escaped == 'n')
				ch = '\n';
			else if (escaped == 'b')
				ch = '\\';
			else
				ch = escaped;
		}
		if (output + 1 >= out_size)
			return -1;
		out[output++] = ch;
	}
	out[output] = '\0';
	return 0;
}

static int runfiles_add_mapping(struct runfiles_view *view,
				const char *logical, const char *physical)
{
	struct manifest_mapping *mapping;

	if (view->mapping_count == view->mapping_capacity) {
		size_t next_capacity = view->mapping_capacity == 0 ? 16 :
				       view->mapping_capacity * 2;
		struct manifest_mapping *next = realloc(
			view->mappings, next_capacity * sizeof(*next));

		if (!next)
			return -1;
		view->mappings = next;
		view->mapping_capacity = next_capacity;
	}
	mapping = &view->mappings[view->mapping_count];
	mapping->logical = strdup(logical);
	mapping->physical = strdup(physical);
	if (!mapping->logical || !mapping->physical) {
		free(mapping->logical);
		free(mapping->physical);
		return -1;
	}
	view->mapping_count++;
	return 0;
}

static int parse_manifest_file(struct runfiles_view *view, const char *path,
			       char *error, size_t error_size)
{
	FILE *file = fopen(path, "rb");
	char *line = NULL;
	size_t capacity = 0;
	ssize_t length;
	size_t line_number = 0;
	int failed = 0;

	if (!file) {
		snprintf(error, error_size, "cannot open runfiles manifest '%s': %s",
			 path, strerror(errno));
		return -1;
	}
	while ((length = getline(&line, &capacity, file)) >= 0) {
		char *space;
		char *logical;
		char *physical;
		size_t raw_length = (size_t)length;

		line_number++;
		while (raw_length > 0 &&
		       (line[raw_length - 1] == '\n' ||
			line[raw_length - 1] == '\r'))
			line[--raw_length] = '\0';
		if (raw_length == 0)
			continue;

		space = memchr(line, ' ', raw_length);
		if (!space) {
			snprintf(error, error_size,
				 "malformed runfiles manifest %s:%zu: missing separator",
				 path, line_number);
			failed = 1;
			break;
		}
		logical = malloc(raw_length + 1);
		physical = malloc(raw_length + 1);
		if (!logical || !physical) {
			free(logical);
			free(physical);
			snprintf(error, error_size, "out of memory");
			failed = 1;
			break;
		}
		if (decode_manifest_field(line, (size_t)(space - line),
					  logical, raw_length + 1) != 0 ||
		    decode_manifest_field(space + 1,
					  raw_length -
						  (size_t)(space + 1 - line),
					  physical, raw_length + 1) != 0) {
			free(logical);
			free(physical);
			snprintf(error, error_size,
				 "runfiles manifest %s:%zu: path exceeds buffer",
				 path, line_number);
			failed = 1;
			break;
		}
		if (runfiles_add_mapping(view, logical, physical) != 0) {
			free(logical);
			free(physical);
			snprintf(error, error_size, "out of memory");
			failed = 1;
			break;
		}
		free(logical);
		free(physical);
	}
	free(line);
	if (ferror(file)) {
		snprintf(error, error_size, "cannot read runfiles manifest '%s'",
			 path);
		failed = 1;
	}
	fclose(file);
	return failed ? -1 : 0;
}

static int resolve_executable_path(const char *argv0, char *out,
				   size_t out_size)
{
	ssize_t length;

	/* Prefer the invoked path so a launcher symlink keeps its own
	 * <launcher>.runfiles directory; /proc/self/exe would resolve the
	 * symlink and lose the target-adjacent runfiles. */
	if (argv0 && argv0[0] && strchr(argv0, '/') != NULL) {
		if (strlen(argv0) + 1 > out_size)
			return -1;
		strcpy(out, argv0);
		return 0;
	}
	length = readlink("/proc/self/exe", out, out_size - 1);
	if (length > 0) {
		out[length] = '\0';
		return 0;
	}
	if (!argv0 || !argv0[0])
		return -1;
	if (strlen(argv0) + 1 > out_size)
		return -1;
	strcpy(out, argv0);
	return 0;
}

static int runfiles_init(const char *argv0, struct runfiles_view *view,
			 char *error, size_t error_size)
{
	const char *manifest = getenv("RUNFILES_MANIFEST_FILE");
	const char *directory = getenv("RUNFILES_DIR");
	struct stat info;

	memset(view, 0, sizeof(*view));

	if (manifest && manifest[0] != '\0') {
		if (parse_manifest_file(view, manifest, error, error_size) !=
		    0)
			return -1;
		view->use_manifest = 1;
		return 0;
	}
	if (directory && directory[0] != '\0') {
		if (!is_directory(directory)) {
			snprintf(error, error_size,
				 "RUNFILES_DIR '%s' is not a directory",
				 directory);
			return -1;
		}
		view->use_manifest = 0;
		view->root_dir = strdup(directory);
		if (!view->root_dir) {
			snprintf(error, error_size, "out of memory");
			return -1;
		}
		return 0;
	}

	{
		char executable[PATH_MAX];
		char candidate[PATH_MAX + 32];

		if (resolve_executable_path(argv0, executable,
					    sizeof(executable)) != 0) {
			snprintf(error, error_size,
				 "cannot locate runfiles: set RUNFILES_DIR or RUNFILES_MANIFEST_FILE");
			return -1;
		}
		if (snprintf(candidate, sizeof(candidate),
			     "%s.runfiles_manifest", executable) <
			    (int)sizeof(candidate) &&
		    is_regular_file(candidate)) {
			if (parse_manifest_file(view, candidate, error,
						error_size) != 0)
				return -1;
			view->use_manifest = 1;
			return 0;
		}
		if (snprintf(candidate, sizeof(candidate), "%s.runfiles",
			     executable) < (int)sizeof(candidate) &&
		    stat(candidate, &info) == 0 && S_ISDIR(info.st_mode)) {
			view->use_manifest = 0;
			view->root_dir = strdup(candidate);
			if (!view->root_dir) {
				snprintf(error, error_size, "out of memory");
				return -1;
			}
			return 0;
		}
	}

	snprintf(error, error_size,
		 "cannot locate runfiles: RUNFILES_DIR and RUNFILES_MANIFEST_FILE are unset and no executable-adjacent runfiles were found");
	return -1;
}

/* Strip a single leading repo-name segment such as "_main/" from a logical
 * runfiles path. "releases/..." is already repo-relative. */
static const char *strip_repo_prefix(const char *logical)
{
	const char *slash;

	if (strncmp(logical, "_main/", 6) == 0)
		return logical + 6;
	if (strncmp(logical, "releases/", 9) == 0 ||
	    strncmp(logical, "publish/", 8) == 0)
		return logical;
	slash = strchr(logical, '/');
	if (slash && slash != logical) {
		const char *after = slash + 1;

		if (strncmp(after, "releases/", 9) == 0 ||
		    strncmp(after, "publish/", 8) == 0)
			return after;
	}
	return logical;
}

static const char *manifest_find(const struct runfiles_view *view,
				 const char *relative)
{
	size_t i;
	size_t relative_length = strlen(relative);

	for (i = 0; i < view->mapping_count; i++) {
		const char *logical =
			strip_repo_prefix(view->mappings[i].logical);
		size_t logical_length = strlen(logical);

		if (logical_length != relative_length)
			continue;
		if (strcmp(logical, relative) == 0)
			return view->mappings[i].physical;
	}
	return NULL;
}

static int directory_find_file(const char *root, const char *relative,
			       char *out, size_t out_size)
{
	char candidate[PATH_MAX];
	char workspace[PATH_MAX];
	const char *workspace_name = NULL;
	DIR *directory;
	struct dirent *entry;

	if (join_path(candidate, sizeof(candidate), root, relative) == 0 &&
	    is_regular_file(candidate)) {
		if (strlen(candidate) + 1 > out_size)
			return -1;
		strcpy(out, candidate);
		return 0;
	}
	{
		char subdir[PATH_MAX];

		if (join_path(subdir, sizeof(subdir), root, "_main") == 0 &&
		    join_path(candidate, sizeof(candidate), subdir,
			      relative) == 0 &&
		    is_regular_file(candidate)) {
			if (strlen(candidate) + 1 > out_size)
				return -1;
			strcpy(out, candidate);
			return 0;
		}
	}
	workspace_name = getenv("TEST_WORKSPACE");
	if (!workspace_name || !workspace_name[0])
		workspace_name = getenv("BUILD_WORKSPACE_NAME");
	if (workspace_name && workspace_name[0] &&
	    strlen(workspace_name) + 1 < sizeof(workspace)) {
		snprintf(workspace, sizeof(workspace), "%s/%s", root,
			 workspace_name);
		if (join_path(candidate, sizeof(candidate), workspace,
			      relative) == 0 &&
		    is_regular_file(candidate)) {
			if (strlen(candidate) + 1 > out_size)
				return -1;
			strcpy(out, candidate);
			return 0;
		}
	}

	directory = opendir(root);
	if (!directory)
		return -1;
	while ((entry = readdir(directory)) != NULL) {
		if (strcmp(entry->d_name, ".") == 0 ||
		    strcmp(entry->d_name, "..") == 0 ||
		    strcmp(entry->d_name, "_main") == 0)
			continue;
		{
			char child[PATH_MAX];
			char nested[PATH_MAX];

			if (join_path(child, sizeof(child), root,
				      entry->d_name) != 0)
				continue;
			if (!is_directory(child))
				continue;
			if (join_path(nested, sizeof(nested), child,
				      relative) != 0)
				continue;
			if (strlen(nested) + 1 > sizeof(candidate))
				continue;
			strcpy(candidate, nested);
		}
		if (is_regular_file(candidate)) {
			closedir(directory);
			if (strlen(candidate) + 1 > out_size)
				return -1;
			strcpy(out, candidate);
			return 0;
		}
	}
	closedir(directory);
	return -1;
}

static int runfiles_find_file(const struct runfiles_view *view,
			      const char *relative, char *out, size_t out_size)
{
	if (view->use_manifest) {
		const char *physical = manifest_find(view, relative);

		if (!physical)
			return -1;
		if (strlen(physical) + 1 > out_size)
			return -1;
		strcpy(out, physical);
		return 0;
	}
	return directory_find_file(view->root_dir, relative, out, out_size);
}

static int collect_dir_archives_recursive(const char *directory,
					  struct archive_list *archives,
					  int depth)
{
	DIR *handle;
	struct dirent *entry;

	if (depth > 32)
		return -1;
	handle = opendir(directory);
	if (!handle)
		return -1;
	while ((entry = readdir(handle)) != NULL) {
		char path[PATH_MAX];
		struct stat info;

		if (strcmp(entry->d_name, ".") == 0 ||
		    strcmp(entry->d_name, "..") == 0)
			continue;
		if (join_path(path, sizeof(path), directory,
			      entry->d_name) != 0)
			continue;
		if (lstat(path, &info) != 0)
			continue;
		if (S_ISDIR(info.st_mode)) {
			if (collect_dir_archives_recursive(path, archives,
							   depth + 1) != 0) {
				closedir(handle);
				return -1;
			}
			continue;
		}
		if (stat(path, &info) == 0 && S_ISREG(info.st_mode)) {
			if (archive_list_push(archives, entry->d_name,
					      path) != 0) {
				closedir(handle);
				return -1;
			}
		}
	}
	closedir(handle);
	return 0;
}

static int collect_archive_dir(const char *base, const char *suffix,
			       struct archive_list *archives)
{
	char directory[PATH_MAX];
	size_t before = archives->count;

	if (suffix[0]) {
		if (snprintf(directory, sizeof(directory), "%s/%s", base,
			     suffix) >= (int)sizeof(directory))
			return 0;
	} else {
		if (strlen(base) + 1 > sizeof(directory))
			return 0;
		strcpy(directory, base);
	}
	if (!is_directory(directory))
		return 0;
	if (collect_dir_archives_recursive(directory, archives, 0) != 0) {
		archives->count = before;
		return -1;
	}
	return archives->count > before ? 1 : 0;
}

static int collect_dir_archives(const char *root, struct archive_list *archives)
{
	const char *workspace_name;
	DIR *directory;
	struct dirent *entry;

	{
		int outcome = collect_archive_dir(root, RELEASES_PREFIX,
						  archives);

		if (outcome < 0)
			return -1;
		if (outcome == 1)
			return 0;
	}
	{
		char main_dir[PATH_MAX];
		int outcome;

		if (join_path(main_dir, sizeof(main_dir), root, "_main") != 0)
			return -1;
		outcome = collect_archive_dir(main_dir, RELEASES_PREFIX,
					      archives);
		if (outcome < 0)
			return -1;
		if (outcome == 1)
			return 0;
	}
	workspace_name = getenv("TEST_WORKSPACE");
	if (!workspace_name || !workspace_name[0])
		workspace_name = getenv("BUILD_WORKSPACE_NAME");
	if (workspace_name && workspace_name[0]) {
		char workspace_dir[PATH_MAX];
		int outcome;

		if (join_path(workspace_dir, sizeof(workspace_dir), root,
			      workspace_name) != 0)
			return -1;
		outcome = collect_archive_dir(workspace_dir, RELEASES_PREFIX,
					      archives);
		if (outcome < 0)
			return -1;
		if (outcome == 1)
			return 0;
	}
	directory = opendir(root);
	if (!directory)
		return -1;
	while ((entry = readdir(directory)) != NULL) {
		char child[PATH_MAX];
		int outcome;

		if (strcmp(entry->d_name, ".") == 0 ||
		    strcmp(entry->d_name, "..") == 0 ||
		    strcmp(entry->d_name, "_main") == 0)
			continue;
		if (join_path(child, sizeof(child), root, entry->d_name) != 0)
			continue;
		if (!is_directory(child))
			continue;
		outcome = collect_archive_dir(child, RELEASES_PREFIX,
					      archives);
		if (outcome < 0) {
			closedir(directory);
			return -1;
		}
		if (outcome == 1) {
			closedir(directory);
			return 0;
		}
	}
	closedir(directory);
	return 0;
}

static const char *logical_basename(const char *path)
{
	const char *slash = strrchr(path, '/');

	return slash ? slash + 1 : path;
}

static int collect_manifest_archives(const struct runfiles_view *view,
				     struct archive_list *archives)
{
	size_t i;
	const char *prefix = RELEASES_PREFIX "/";
	size_t prefix_length = strlen(prefix);

	for (i = 0; i < view->mapping_count; i++) {
		const char *logical =
			strip_repo_prefix(view->mappings[i].logical);

		if (strncmp(logical, prefix, prefix_length) != 0)
			continue;
		{
			const char *rest = logical + prefix_length;
			const char *name = logical_basename(rest);

			if (!name[0])
				continue;
			if (archive_list_push(archives, name,
					      view->mappings[i].physical) != 0)
				return -1;
		}
	}
	return 0;
}

static int read_targets_manifest(const struct runfiles_view *view,
				 struct string_list *targets, char *error,
				 size_t error_size)
{
	char path[PATH_MAX];
	FILE *file;
	char *line = NULL;
	size_t capacity = 0;
	ssize_t length;

	if (runfiles_find_file(view, TARGETS_RELATIVE, path,
			       sizeof(path)) != 0) {
		snprintf(error, error_size,
			 "missing target manifest runfile '%s'",
			 TARGETS_RELATIVE);
		return -1;
	}
	file = fopen(path, "rb");
	if (!file) {
		snprintf(error, error_size,
			 "cannot open target manifest '%s': %s", path,
			 strerror(errno));
		return -1;
	}
	while ((length = getline(&line, &capacity, file)) >= 0) {
		char *start = line;
		char *end;

		while (*start && isspace((unsigned char)*start))
			start++;
		end = start + strlen(start);
		while (end > start &&
		       isspace((unsigned char)end[-1]))
			end--;
		*end = '\0';
		if (start == end)
			continue;
		if (string_list_push(targets, start) != 0) {
			free(line);
			fclose(file);
			snprintf(error, error_size, "out of memory");
			return -1;
		}
	}
	free(line);
	if (ferror(file)) {
		fclose(file);
		snprintf(error, error_size,
			 "cannot read target manifest '%s'", path);
		return -1;
	}
	fclose(file);
	if (targets->count == 0) {
		snprintf(error, error_size,
			 "target manifest '%s' is empty", TARGETS_RELATIVE);
		return -1;
	}
	return 0;
}

static int compare_archive_name(const void *left, const void *right)
{
	const struct archive_entry *a = left;
	const struct archive_entry *b = right;

	return strcmp(a->name, b->name);
}

static int validate_archives(struct archive_list *archives, char *error,
			     size_t error_size)
{
	size_t i;
	size_t j;

	if (archives->count == 0) {
		snprintf(error, error_size,
			 "no archive files found under runfiles prefix '%s/'",
			 RELEASES_PREFIX);
		return -1;
	}
	for (i = 0; i < archives->count; i++) {
		const char *name = archives->items[i].name;

		if (!name[0] || strcmp(name, ".") == 0 ||
		    strcmp(name, "..") == 0 ||
		    strchr(name, '/') != NULL) {
			snprintf(error, error_size,
				 "invalid archive file name '%s'", name);
			return -1;
		}
		for (j = i + 1; j < archives->count; j++) {
			if (strcmp(name, archives->items[j].name) == 0) {
				snprintf(error, error_size,
					 "duplicate archive basename '%s'",
					 name);
				return -1;
			}
		}
	}
	qsort(archives->items, archives->count,
	      sizeof(archives->items[0]), compare_archive_name);
	return 0;
}

/* ------------------------------------------------------------------ */
/* Workspace, git preflight, freshness                                 */
/* ------------------------------------------------------------------ */

static int resolve_workspace(const struct options *options, char *out,
			     size_t out_size, char *error, size_t error_size)
{
	char buffer[PATH_MAX];
	const char *source = options->workspace;

	if (!source || !source[0]) {
		const char *environment =
			getenv("BUILD_WORKSPACE_DIRECTORY");

		if (environment && environment[0])
			source = environment;
	}
	if (!source || !source[0]) {
		if (!getcwd(buffer, sizeof(buffer))) {
			snprintf(error, error_size,
				 "cannot determine working directory: %s",
				 strerror(errno));
			return -1;
		}
		source = buffer;
	}
	if (!realpath(source, out)) {
		snprintf(error, error_size,
			 "cannot resolve workspace directory '%s': %s",
			 source, strerror(errno));
		return -1;
	}
	if (!is_directory(out)) {
		snprintf(error, error_size,
			 "workspace path '%s' is not a directory", out);
		return -1;
	}
	return 0;
}

static int resolve_release_config(const struct options *options,
				  const char **out, char *error,
				  size_t error_size)
{
	const char *environment;

	if (options->release_config) {
		if (!options->release_config[0]) {
			snprintf(error, error_size,
				 "release config name must not be empty");
			return -1;
		}
		*out = options->release_config;
		return 0;
	}
	environment = getenv("BAZEL_RELEASE_CONFIG");
	if (environment) {
		if (!environment[0]) {
			snprintf(error, error_size,
				 "BAZEL_RELEASE_CONFIG is set but empty");
			return -1;
		}
		*out = environment;
		return 0;
	}
	*out = DEFAULT_RELEASE_CONFIG;
	return 0;
}

static int resolve_bazel(const struct options *options, const char **out,
			 char *error, size_t error_size)
{
	const char *environment;

	if (options->bazel) {
		if (!options->bazel[0]) {
			snprintf(error, error_size,
				 "bazel executable must not be empty");
			return -1;
		}
		*out = options->bazel;
		return 0;
	}
	environment = getenv("BAZEL");
	if (environment) {
		if (!environment[0]) {
			snprintf(error, error_size,
				 "BAZEL is set but empty");
			return -1;
		}
		*out = environment;
		return 0;
	}
	environment = getenv("BAZEL_COMMAND");
	if (environment) {
		if (!environment[0]) {
			snprintf(error, error_size,
				 "BAZEL_COMMAND is set but empty");
			return -1;
		}
		*out = environment;
		return 0;
	}
	*out = DEFAULT_BAZEL;
	return 0;
}

static int run_child_command(char *const argv[], const char *working_directory,
			     char *error, size_t error_size)
{
	pid_t pid = fork();
	int status;

	if (pid < 0) {
		snprintf(error, error_size, "fork failed: %s",
			 strerror(errno));
		return -1;
	}
	if (pid == 0) {
		int devnull = open("/dev/null", O_RDWR);

		if (devnull >= 0) {
			dup2(devnull, STDIN_FILENO);
			dup2(devnull, STDOUT_FILENO);
			dup2(devnull, STDERR_FILENO);
			if (devnull > STDERR_FILENO)
				close(devnull);
		}
		if (chdir(working_directory) != 0)
			_exit(126);
		execvp(argv[0], argv);
		_exit(127);
	}
	if (waitpid(pid, &status, 0) < 0) {
		snprintf(error, error_size, "waitpid failed: %s",
			 strerror(errno));
		return -1;
	}
	if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
		return 0;
	if (WIFEXITED(status))
		snprintf(error, error_size, "exited with status %d",
			 WEXITSTATUS(status));
	else if (WIFSIGNALED(status))
		snprintf(error, error_size, "killed by signal %d",
			 WTERMSIG(status));
	else
		snprintf(error, error_size, "failed");
	return -1;
}

static char *join_targets(const struct string_list *targets)
{
	size_t total = 1;
	size_t i;
	char *joined;
	char *cursor;

	for (i = 0; i < targets->count; i++)
		total += strlen(targets->items[i]) + 1;
	joined = malloc(total);
	if (!joined)
		return NULL;
	cursor = joined;
	for (i = 0; i < targets->count; i++) {
		size_t length = strlen(targets->items[i]);

		if (i > 0)
			*cursor++ = ' ';
		memcpy(cursor, targets->items[i], length);
		cursor += length;
	}
	*cursor = '\0';
	return joined;
}

static int check_freshness(const char *bazel, const char *release_config,
			   const char *workspace,
			   const struct string_list *targets, char *error,
			   size_t error_size)
{
	char config_flag[PATH_MAX];
	char child_error[256];
	char **argv;
	size_t argv_size = targets->count + 6;
	size_t i;
	int index;
	int failed = 0;

	if (snprintf(config_flag, sizeof(config_flag), "--config=%s",
		     release_config) >= (int)sizeof(config_flag)) {
		snprintf(error, error_size, "release config name is too long");
		return -1;
	}
	argv = calloc(argv_size, sizeof(*argv));
	if (!argv) {
		snprintf(error, error_size, "out of memory");
		return -1;
	}

	index = 0;
	argv[index++] = (char *)bazel;
	argv[index++] = (char *)"cquery";
	argv[index++] = (char *)"--output=files";
	argv[index++] = config_flag;
	for (i = 0; i < targets->count; i++)
		argv[index++] = targets->items[i];
	argv[index] = NULL;
	if (run_child_command(argv, workspace, child_error,
			      sizeof(child_error)) != 0) {
		failed = 1;
	} else {
		index = 0;
		argv[index++] = (char *)bazel;
		argv[index++] = (char *)"build";
		argv[index++] = (char *)"--check_up_to_date";
		argv[index++] = config_flag;
		for (i = 0; i < targets->count; i++)
			argv[index++] = targets->items[i];
		argv[index] = NULL;
		if (run_child_command(argv, workspace, child_error,
				      sizeof(child_error)) != 0)
			failed = 1;
	}
	free(argv);
	if (failed) {
		char *joined = join_targets(targets);

		if (!joined) {
			snprintf(error, error_size, "out of memory");
			return -1;
		}
		snprintf(error, error_size,
			 "release artifacts are stale for targets %s (%s); rebuild with: bazel build --config=%s %s",
			 joined, child_error, release_config, joined);
		free(joined);
		return -1;
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* Output directory, naming, copying                                   */
/* ------------------------------------------------------------------ */

static int mkdir_p(const char *path, char *error, size_t error_size)
{
	char buffer[PATH_MAX];
	size_t length;
	size_t i;

	if (strlen(path) + 1 > sizeof(buffer)) {
		snprintf(error, error_size, "path is too long: '%s'", path);
		return -1;
	}
	strcpy(buffer, path);
	length = strlen(buffer);
	while (length > 1 && buffer[length - 1] == '/')
		buffer[--length] = '\0';
	for (i = 1; i <= length; i++) {
		if (buffer[i] != '/' && buffer[i] != '\0')
			continue;
		buffer[i] = '\0';
		if (mkdir(buffer, 0755) != 0 && errno != EEXIST) {
			snprintf(error, error_size,
				 "cannot create directory '%s': %s", buffer,
				 strerror(errno));
			return -1;
		}
		if (!is_directory(buffer)) {
			snprintf(error, error_size,
				 "'%s' exists but is not a directory", buffer);
			return -1;
		}
		if (i == length)
			break;
		buffer[i] = '/';
	}
	return 0;
}

static int versioned_name(const char *basename, const char *tag, char *out,
			  size_t out_size, char *error, size_t error_size)
{
	static const char *const suffixes[] = {
		".tar.gz", ".tgz", ".tar", ".zip",
	};
	size_t suffix_count = sizeof(suffixes) / sizeof(suffixes[0]);
	size_t i;
	int written = -1;

	for (i = 0; i < suffix_count; i++) {
		size_t suffix_length = strlen(suffixes[i]);
		size_t base_length = strlen(basename);

		if (base_length > suffix_length &&
		    strcmp(basename + base_length - suffix_length,
			   suffixes[i]) == 0) {
			size_t stem_length = base_length - suffix_length;
			int result = snprintf(out, out_size, "%.*s-%s%s",
					      (int)stem_length, basename, tag,
					      suffixes[i]);

			if (result < 0 || (size_t)result >= out_size)
				written = -1;
			else
				written = result;
			goto checked;
		}
	}
	written = snprintf(out, out_size, "%s-%s", basename, tag);
checked:
	if (written < 0 || (size_t)written >= out_size) {
		snprintf(error, error_size,
			 "versioned destination name is too long for '%s'",
			 basename);
		return -1;
	}
	return 0;
}

static int copy_file(const char *source, const char *destination, char *error,
		     size_t error_size)
{
	int in_fd;
	int out_fd;
	char buffer[65536];

	in_fd = open(source, O_RDONLY);
	if (in_fd < 0) {
		snprintf(error, error_size, "cannot open archive '%s': %s",
			 source, strerror(errno));
		return -1;
	}
	out_fd = open(destination, O_WRONLY | O_CREAT | O_EXCL, 0644);
	if (out_fd < 0) {
		snprintf(error, error_size,
			 "cannot create temporary file '%s': %s", destination,
			 strerror(errno));
		close(in_fd);
		return -1;
	}
	for (;;) {
		ssize_t count = read(in_fd, buffer, sizeof(buffer));
		size_t offset = 0;

		if (count < 0) {
			if (errno == EINTR)
				continue;
			snprintf(error, error_size,
				 "cannot read archive '%s': %s", source,
				 strerror(errno));
			close(in_fd);
			close(out_fd);
			return -1;
		}
		if (count == 0)
			break;
		while (offset < (size_t)count) {
			ssize_t written = write(out_fd, buffer + offset,
						(size_t)count - offset);

			if (written < 0) {
				if (errno == EINTR)
					continue;
				snprintf(error, error_size,
					 "cannot write '%s': %s", destination,
					 strerror(errno));
				close(in_fd);
				close(out_fd);
				return -1;
			}
			offset += (size_t)written;
		}
	}
	if (fchmod(out_fd, 0644) != 0) {
		snprintf(error, error_size,
			 "cannot set permissions on '%s': %s", destination,
			 strerror(errno));
		close(in_fd);
		close(out_fd);
		return -1;
	}
	if (close(out_fd) != 0) {
		snprintf(error, error_size, "cannot close '%s': %s",
			 destination, strerror(errno));
		close(in_fd);
		return -1;
	}
	if (close(in_fd) != 0) {
		snprintf(error, error_size, "cannot close archive '%s': %s",
			 source, strerror(errno));
		return -1;
	}
	return 0;
}

static int publish_archives(const struct archive_list *archives,
			    const char *tag, char *error, size_t error_size)
{
	const char *home = getenv("HOME");
	char downloads[PATH_MAX];
	char **destinations = NULL;
	char **temporaries = NULL;
	char (*digests)[65] = NULL;
	size_t i;
	int failed = 0;

	if (!home || !home[0]) {
		snprintf(error, error_size, "HOME is not set");
		return -1;
	}
	if (join_path(downloads, sizeof(downloads), home, "Downloads") != 0) {
		snprintf(error, error_size, "HOME path is too long");
		return -1;
	}
	if (mkdir_p(downloads, error, error_size) != 0)
		return -1;

	destinations = calloc(archives->count, sizeof(*destinations));
	temporaries = calloc(archives->count, sizeof(*temporaries));
	digests = calloc(archives->count, sizeof(*digests));
	if (!destinations || !temporaries || !digests) {
		snprintf(error, error_size, "out of memory");
		goto cleanup;
	}

	for (i = 0; i < archives->count; i++) {
		char versioned[PATH_MAX];
		char destination[PATH_MAX];
		char temporary[PATH_MAX];
		int written;

		if (versioned_name(archives->items[i].name, tag, versioned,
				   sizeof(versioned), error,
				   error_size) != 0) {
			failed = 1;
			goto cleanup;
		}
		if (join_path(destination, sizeof(destination), downloads,
			      versioned) != 0) {
			snprintf(error, error_size,
				 "destination path is too long for '%s'",
				 versioned);
			failed = 1;
			goto cleanup;
		}
		written = snprintf(temporary, sizeof(temporary), "%s.tmp.%ld",
				   destination, (long)getpid());
		if (written < 0 || (size_t)written >= sizeof(temporary)) {
			snprintf(error, error_size,
				 "temporary path is too long for '%s'",
				 destination);
			failed = 1;
			goto cleanup;
		}
		destinations[i] = strdup(destination);
		temporaries[i] = strdup(temporary);
		if (!destinations[i] || !temporaries[i]) {
			snprintf(error, error_size, "out of memory");
			failed = 1;
			goto cleanup;
		}
		unlink(temporaries[i]);
		if (copy_file(archives->items[i].source_path,
			      temporaries[i], error, error_size) != 0) {
			failed = 1;
			goto cleanup;
		}
		if (sha256_file_hex(temporaries[i], digests[i], error,
				    error_size) != 0) {
			failed = 1;
			goto cleanup;
		}
	}

	for (i = 0; i < archives->count; i++) {
		if (rename(temporaries[i], destinations[i]) != 0) {
			snprintf(error, error_size,
				 "cannot install '%s': %s", destinations[i],
				 strerror(errno));
			failed = 1;
			goto cleanup;
		}
		free(temporaries[i]);
		temporaries[i] = NULL;
	}
	for (i = 0; i < archives->count; i++) {
		if (printf("%s  %s\n", digests[i], destinations[i]) < 0)
			failed = 1;
	}
	if (fflush(stdout) != 0)
		failed = 1;
	if (failed && error[0] == '\0')
		snprintf(error, error_size, "failed to write output");

cleanup:
	if (temporaries) {
		for (i = 0; i < archives->count; i++) {
			if (temporaries[i]) {
				unlink(temporaries[i]);
				free(temporaries[i]);
			}
		}
		free(temporaries);
	}
	if (destinations) {
		for (i = 0; i < archives->count; i++)
			free(destinations[i]);
		free(destinations);
	}
	free(digests);
	return failed ? -1 : 0;
}

int main(int argc, char **argv)
{
	struct options options;
	struct runfiles_view runfiles;
	struct string_list targets = { 0 };
	struct archive_list archives = { 0 };
	char error[ERROR_BUFFER_SIZE];
	char workspace[PATH_MAX];
	char tag[TAG_BUFFER_SIZE];
	const char *release_config = NULL;
	const char *bazel = NULL;
	int show_help = 0;
	int result = 1;

	if (parse_args(argc, argv, &options, &show_help) != 0) {
		print_usage(stderr, argv[0]);
		return 2;
	}
	if (show_help) {
		print_usage(stdout, argv[0]);
		return 0;
	}

	memset(&runfiles, 0, sizeof(runfiles));
	error[0] = '\0';

	if (resolve_release_config(&options, &release_config, error,
				   sizeof(error)) != 0) {
		report("%s", error);
		goto cleanup;
	}
	if (resolve_bazel(&options, &bazel, error, sizeof(error)) != 0) {
		report("%s", error);
		goto cleanup;
	}
	if (resolve_workspace(&options, workspace, sizeof(workspace), error,
			      sizeof(error)) != 0) {
		report("%s", error);
		goto cleanup;
	}
	if (runfiles_init(argv[0], &runfiles, error, sizeof(error)) != 0) {
		report("%s", error);
		goto cleanup;
	}
	if (read_targets_manifest(&runfiles, &targets, error,
				  sizeof(error)) != 0) {
		report("%s", error);
		goto cleanup;
	}
	if (runfiles.use_manifest) {
		if (collect_manifest_archives(&runfiles, &archives) != 0) {
			report("out of memory");
			goto cleanup;
		}
	} else {
		if (collect_dir_archives(runfiles.root_dir, &archives) != 0) {
			report("cannot scan runfiles releases directory");
			goto cleanup;
		}
	}
	if (validate_archives(&archives, error, sizeof(error)) != 0) {
		report("%s", error);
		goto cleanup;
	}

	{
		const char *branch =
			options.branch && options.branch[0] ? options.branch :
							     DEFAULT_BRANCH;

		error[0] = '\0';
		if (harness_git_init(workspace, branch, error,
				     sizeof(error)) != 0) {
			report("%s", error);
			harness_git_deinit();
			goto cleanup;
		}
		error[0] = '\0';
		if (harness_git_preflight(error, sizeof(error)) != 0) {
			report("%s", error);
			harness_git_deinit();
			goto cleanup;
		}
		if (harness_git_stable_tag(tag, sizeof(tag)) != 0) {
			report("failed to read validated tag");
			harness_git_deinit();
			goto cleanup;
		}
		harness_git_deinit();
	}

	error[0] = '\0';
	if (check_freshness(bazel, release_config, workspace, &targets, error,
			    sizeof(error)) != 0) {
		report("%s", error);
		goto cleanup;
	}

	error[0] = '\0';
	if (publish_archives(&archives, tag, error, sizeof(error)) != 0) {
		report("%s", error);
		goto cleanup;
	}
	result = 0;

cleanup:
	archive_list_free(&archives);
	string_list_free(&targets);
	runfiles_view_free(&runfiles);
	return result;
}
