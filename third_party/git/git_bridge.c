#define USE_THE_REPOSITORY_VARIABLE

#include "git-compat-util.h"
#include "abspath.h"
#include "common-init.h"
#include "commit-reach.h"
#include "config.h"
#include "environment.h"
#include "hash.h"
#include "hex.h"
#include "ident.h"
#include "object.h"
#include "object-name.h"
#include "odb.h"
#include "pathspec.h"
#include "read-cache.h"
#include "refs.h"
#include "refspec.h"
#include "remote.h"
#include "repo-settings.h"
#include "repository.h"
#include "setup.h"
#include "strbuf.h"
#include "transport.h"
#include "wt-status.h"

#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "git_bridge.h"

#define BRIDGE_TAG_PREFIX "refs/tags/"
#define BRIDGE_MAX_REMOTE_REFS (1u << 20)
#define BRIDGE_MAX_REF_NAME (1u << 20)

struct git_bridge_repo {
	int active;
};

static void sanitize_reason(char *text);
static int make_stderr_file(char *path, size_t path_size);

static int runtime_initialized;
static int repository_ready;
static struct git_bridge_repo bridge_instance;

static const char *const tracked_env_names[] = {
	GIT_DIR_ENVIRONMENT,
	GIT_WORK_TREE_ENVIRONMENT,
	GIT_PREFIX_ENVIRONMENT,
	GIT_IMPLICIT_WORK_TREE_ENVIRONMENT,
};

#define TRACKED_ENV_COUNT (sizeof(tracked_env_names) / sizeof(tracked_env_names[0]))

static char *saved_env_values[TRACKED_ENV_COUNT];
static int saved_env_active;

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

static void append_error_line(char *error, size_t error_size, const char *fmt,
			      ...)
{
	va_list args;
	size_t length;
	size_t remaining;
	int needed;

	if (!error || error_size == 0)
		return;

	length = strlen(error);
	if (length >= error_size - 1)
		return;
	if (length > 0) {
		if (length + 1 >= error_size)
			return;
		error[length++] = '\n';
		error[length] = '\0';
	}

	remaining = error_size - length;
	va_start(args, fmt);
	needed = vsnprintf(error + length, remaining, fmt, args);
	va_end(args);
	if (needed < 0) {
		error[length] = '\0';
		return;
	}
	if ((size_t)needed >= remaining)
		length = error_size - 1;
	else
		length += (size_t)needed;
	error[length] = '\0';
}

static int repo_is_active(const struct git_bridge_repo *repo)
{
	return repo && repo == &bridge_instance && repo->active;
}

static void snapshot_environment(void)
{
	size_t i;

	if (saved_env_active)
		return;

	for (i = 0; i < TRACKED_ENV_COUNT; i++) {
		const char *value = getenv(tracked_env_names[i]);
		saved_env_values[i] = value ? xstrdup(value) : NULL;
	}
	saved_env_active = 1;
}

static void restore_environment(void)
{
	size_t i;

	if (!saved_env_active)
		return;

	for (i = 0; i < TRACKED_ENV_COUNT; i++) {
		if (saved_env_values[i])
			setenv(tracked_env_names[i], saved_env_values[i], 1);
		else
			unsetenv(tracked_env_names[i]);
		free(saved_env_values[i]);
		saved_env_values[i] = NULL;
	}
	saved_env_active = 0;
}

static void release_repository_state(void)
{
	if (!repository_ready)
		return;

	repo_clear(the_repository);
	memset(the_repository, 0, sizeof(*the_repository));
	repository_ready = 0;
}

static int prepare_git_runtime(void)
{
	static const char *git_argv[] = { "harness-git", NULL };

	if (!runtime_initialized) {
		init_git(git_argv);
		runtime_initialized = 1;
		repository_ready = 1;
		return 0;
	}

	if (!repository_ready) {
		initialize_repository(the_repository);
		repository_ready = 1;
	}

	return 0;
}

static char *make_absolute_path(const char *path, const char *cwd)
{
	if (is_absolute_path(path))
		return xstrdup(path);
	if (strcmp(path, ".") == 0)
		return xstrdup(cwd);
	return xstrfmt("%s/%s", cwd, path);
}

static int normalize_repository_paths(void)
{
	struct strbuf cwd = STRBUF_INIT;
	struct set_gitdir_args args;
	char *gitdir;
	char *commondir;
	char *graft_file;
	char *index_file;

	if (strbuf_getcwd(&cwd) < 0)
		return -1;

	gitdir = make_absolute_path(the_repository->gitdir, cwd.buf);
	commondir = make_absolute_path(the_repository->commondir, cwd.buf);
	graft_file = make_absolute_path(the_repository->graft_file, cwd.buf);
	index_file = make_absolute_path(the_repository->index_file, cwd.buf);

	args.commondir = commondir;
	args.graft_file = graft_file;
	args.index_file = index_file;
	args.disable_ref_updates = the_repository->disable_ref_updates;
	repo_set_gitdir(the_repository, gitdir, &args);
	setenv(GIT_DIR_ENVIRONMENT, gitdir, 1);

	odb_free(the_repository->objects);
	the_repository->objects = odb_new(the_repository, ODB_NEW_HONOR_ENV);

	free(gitdir);
	free(commondir);
	free(graft_file);
	free(index_file);
	strbuf_release(&cwd);
	return 0;
}

struct git_bridge_repo *git_bridge_open(const char *repo_path, char *error,
					size_t error_size)
{
	struct strbuf saved_cwd = STRBUF_INIT;
	struct strbuf cwd_error = STRBUF_INIT;
	int nongit = 0;
	int restore_failed;

	if (error && error_size > 0)
		error[0] = '\0';

	if (!repo_path || repo_path[0] == '\0') {
		write_error(error, error_size,
			    "repo_path must be a non-empty path");
		return NULL;
	}
	if (bridge_instance.active) {
		write_error(error, error_size, "repository already open");
		return NULL;
	}

	prepare_git_runtime();
	snapshot_environment();

	if (strbuf_getcwd(&saved_cwd) < 0) {
		write_error(error, error_size,
			    "unable to determine current working directory");
		restore_environment();
		return NULL;
	}

	if (chdir(repo_path) < 0) {
		write_error(error, error_size, "cannot change to '%s': %s",
			    repo_path, strerror(errno));
		strbuf_release(&saved_cwd);
		restore_environment();
		return NULL;
	}

	setup_git_directory_gently(the_repository, &nongit);

	if (!nongit && the_repository->gitdir && the_repository->objects &&
	    normalize_repository_paths() < 0) {
		if (chdir(saved_cwd.buf) < 0)
			write_error(error, error_size,
				    "unable to normalize repository paths for '%s' and cannot restore working directory '%s': %s",
				    repo_path, saved_cwd.buf, strerror(errno));
		else
			write_error(error, error_size,
				    "unable to normalize repository paths for '%s'",
				    repo_path);
		strbuf_release(&saved_cwd);
		release_repository_state();
		restore_environment();
		return NULL;
	}

	restore_failed = chdir(saved_cwd.buf) < 0;
	if (restore_failed) {
		strbuf_addf(&cwd_error, "cannot restore working directory '%s': %s",
			    saved_cwd.buf, strerror(errno));
	}
	strbuf_release(&saved_cwd);

	if (restore_failed || nongit || !the_repository->gitdir ||
	    !the_repository->objects) {
		if (restore_failed)
			write_error(error, error_size, "%s", cwd_error.buf);
		else
			write_error(error, error_size,
				    "not a git repository: '%s'", repo_path);
		strbuf_release(&cwd_error);
		release_repository_state();
		restore_environment();
		return NULL;
	}

	strbuf_release(&cwd_error);
	bridge_instance.active = 1;
	return &bridge_instance;
}

void git_bridge_close(struct git_bridge_repo *repo)
{
	if (repo && repo != &bridge_instance)
		return;

	if (repo)
		repo->active = 0;
	release_repository_state();
	restore_environment();
}

int git_bridge_head_symbolic(struct git_bridge_repo *repo, int *is_symbolic,
			     char *ref_name, size_t ref_name_size, char *error,
			     size_t error_size)
{
	struct ref_store *refs;
	struct strbuf referent = STRBUF_INIT;
	size_t length;
	int result;

	if (error && error_size > 0)
		error[0] = '\0';
	if (is_symbolic)
		*is_symbolic = 0;
	if (ref_name && ref_name_size > 0)
		ref_name[0] = '\0';

	if (!repo_is_active(repo)) {
		write_error(error, error_size, "repository is not open");
		return -1;
	}
	if (!is_symbolic || !ref_name || ref_name_size == 0) {
		write_error(error, error_size, "invalid argument");
		return -1;
	}

	refs = get_main_ref_store(the_repository);
	if (!refs) {
		write_error(error, error_size,
			    "cannot access reference store");
		return -1;
	}

	result = refs_read_symbolic_ref(refs, "HEAD", &referent);
	if (result == 0) {
		length = strlen(referent.buf);
		if (length + 1 > ref_name_size) {
			write_error(error, error_size,
				    "reference name buffer too small");
			strbuf_release(&referent);
			return -1;
		}
		memcpy(ref_name, referent.buf, length + 1);
		*is_symbolic = 1;
	} else if (result == NOT_A_SYMREF) {
		*is_symbolic = 0;
	} else {
		write_error(error, error_size,
			    "cannot read HEAD symbolic reference");
		strbuf_release(&referent);
		return -1;
	}

	strbuf_release(&referent);
	return 0;
}

int git_bridge_resolve_head(struct git_bridge_repo *repo, char *out_oid,
			    size_t out_oid_size, char *error,
			    size_t error_size)
{
	struct ref_store *refs;
	struct object_id oid;
	const char *resolved;
	int flags = 0;

	if (error && error_size > 0)
		error[0] = '\0';
	if (out_oid && out_oid_size > 0)
		out_oid[0] = '\0';

	if (!repo_is_active(repo)) {
		write_error(error, error_size, "repository is not open");
		return -1;
	}
	if (!out_oid || out_oid_size < GIT_BRIDGE_OID_HEX_SIZE) {
		write_error(error, error_size, "output buffer too small");
		return -1;
	}

	if (!the_repository->objects) {
		write_error(error, error_size,
			    "cannot resolve HEAD to a commit");
		return -1;
	}

	refs = get_main_ref_store(the_repository);
	if (!refs) {
		write_error(error, error_size,
			    "cannot resolve HEAD to a commit");
		return -1;
	}

	resolved = refs_resolve_ref_unsafe(refs, "HEAD", RESOLVE_REF_READING,
					   &oid, &flags);
	if (!resolved || (flags & REF_ISBROKEN) || is_null_oid(&oid)) {
		write_error(error, error_size,
			    "cannot resolve HEAD to a commit");
		return -1;
	}

	if (!oid_to_hex_r(out_oid, &oid)) {
		out_oid[0] = '\0';
		write_error(error, error_size,
			    "failed to format HEAD object ID");
		return -1;
	}

	return 0;
}

struct tag_scan {
	const struct object_id *head_oid;
	struct git_bridge_tag *items;
	size_t count;
	size_t capacity;
};

static void free_tag_scan(struct tag_scan *scan)
{
	size_t i;

	for (i = 0; i < scan->count; i++)
		free(scan->items[i].name);
	free(scan->items);
	scan->items = NULL;
	scan->count = 0;
	scan->capacity = 0;
}

static int collect_tag_cb(const struct reference *ref, void *cb_data)
{
	struct tag_scan *scan = cb_data;
	struct object_id peeled;
	struct git_bridge_tag *item;
	const char *name;
	int annotated;

	if (!ref->oid || is_null_oid(ref->oid))
		return 0;

	if (reference_get_peeled_oid(the_repository, ref, &peeled) < 0)
		oidcpy(&peeled, ref->oid);
	if (scan->head_oid && !oideq(&peeled, scan->head_oid))
		return 0;

	if (strncmp(ref->name, BRIDGE_TAG_PREFIX,
		    strlen(BRIDGE_TAG_PREFIX)) != 0)
		return 0;
	name = ref->name + strlen(BRIDGE_TAG_PREFIX);

	if (scan->count == scan->capacity) {
		size_t new_capacity = scan->capacity ? scan->capacity * 2 : 4;
		scan->items = xrealloc(scan->items,
				       new_capacity * sizeof(*scan->items));
		scan->capacity = new_capacity;
	}

	annotated = odb_read_object_info(the_repository->objects, ref->oid,
					 NULL) == OBJ_TAG;
	item = &scan->items[scan->count];
	memset(item, 0, sizeof(*item));
	item->name = xstrdup(name);
	oid_to_hex_r(item->oid, ref->oid);
	oid_to_hex_r(item->peeled_oid, &peeled);
	item->is_annotated = annotated;
	scan->count++;
	return 0;
}

int git_bridge_tags_at_head(struct git_bridge_repo *repo, const char *head_oid,
			    struct git_bridge_tag_list *out, char *error,
			    size_t error_size)
{
	struct refs_for_each_ref_options opts = {
		.prefix = BRIDGE_TAG_PREFIX,
		.flags = REFS_FOR_EACH_INCLUDE_BROKEN,
	};
	struct tag_scan scan;
	struct ref_store *refs;
	struct object_id head_object;
	int iteration_result;

	if (error && error_size > 0)
		error[0] = '\0';
	if (out)
		memset(out, 0, sizeof(*out));

	if (!repo_is_active(repo)) {
		write_error(error, error_size, "repository is not open");
		return -1;
	}
	if (!out || !head_oid || get_oid_hex(head_oid, &head_object) < 0) {
		write_error(error, error_size, "invalid HEAD object ID");
		return -1;
	}

	memset(&scan, 0, sizeof(scan));
	scan.head_oid = &head_object;

	refs = get_main_ref_store(the_repository);
	if (!refs) {
		write_error(error, error_size,
			    "cannot access reference store");
		return -1;
	}

	iteration_result = refs_for_each_ref_ext(refs, collect_tag_cb,
						 &scan, &opts);
	if (iteration_result < 0) {
		write_error(error, error_size, "failed to iterate tags");
		free_tag_scan(&scan);
		return -1;
	}

	out->items = scan.items;
	out->count = scan.count;
	return 0;
}

int git_bridge_list_tags(struct git_bridge_repo *repo,
			 struct git_bridge_tag_list *out, char *error,
			 size_t error_size)
{
	struct refs_for_each_ref_options opts = {
		.prefix = BRIDGE_TAG_PREFIX,
		.flags = REFS_FOR_EACH_INCLUDE_BROKEN,
	};
	struct tag_scan scan;
	struct ref_store *refs;
	int iteration_result;

	if (error && error_size > 0)
		error[0] = '\0';
	if (out)
		memset(out, 0, sizeof(*out));

	if (!repo_is_active(repo)) {
		write_error(error, error_size, "repository is not open");
		return -1;
	}
	if (!out) {
		write_error(error, error_size, "invalid argument");
		return -1;
	}

	memset(&scan, 0, sizeof(scan));
	refs = get_main_ref_store(the_repository);
	if (!refs) {
		write_error(error, error_size,
			    "cannot access reference store");
		return -1;
	}

	iteration_result = refs_for_each_ref_ext(refs, collect_tag_cb,
						 &scan, &opts);
	if (iteration_result < 0) {
		write_error(error, error_size, "failed to iterate tags");
		free_tag_scan(&scan);
		return -1;
	}

	out->items = scan.items;
	out->count = scan.count;
	return 0;
}

int git_bridge_tag_reachable_from_head(struct git_bridge_repo *repo,
				       const char *tag_name, int *reachable,
				       char *error, size_t error_size)
{
	struct ref_store *refs;
	struct object_id head_oid;
	struct object_id tag_oid;
	struct commit *head_commit;
	struct commit *tag_commit;
	char tag_ref[PATH_MAX];
	const char *resolved;
	int result;

	if (error && error_size > 0)
		error[0] = '\0';
	if (reachable)
		*reachable = 0;

	if (!repo_is_active(repo)) {
		write_error(error, error_size, "repository is not open");
		return -1;
	}
	if (!reachable || !tag_name || tag_name[0] == '\0') {
		write_error(error, error_size, "invalid argument");
		return -1;
	}
	if (snprintf(tag_ref, sizeof(tag_ref), "%s%s", BRIDGE_TAG_PREFIX,
		     tag_name) >= (int)sizeof(tag_ref)) {
		write_error(error, error_size, "tag name is too long");
		return -1;
	}

	refs = get_main_ref_store(the_repository);
	if (!refs) {
		write_error(error, error_size,
			    "cannot access reference store");
		return -1;
	}
	resolved = refs_resolve_ref_unsafe(refs, "HEAD", RESOLVE_REF_READING,
					   &head_oid, NULL);
	if (!resolved) {
		write_error(error, error_size,
			    "cannot resolve HEAD to a commit");
		return -1;
	}
	resolved = refs_resolve_ref_unsafe(refs, tag_ref, RESOLVE_REF_READING,
					   &tag_oid, NULL);
	if (!resolved) {
		write_error(error, error_size, "tag '%s' does not exist",
			    tag_name);
		return -1;
	}

	head_commit = lookup_commit_reference_gently(the_repository, &head_oid,
						     1);
	tag_commit = lookup_commit_reference_gently(the_repository, &tag_oid, 1);
	if (!head_commit) {
		write_error(error, error_size, "HEAD is not a commit");
		return -1;
	}
	if (!tag_commit) {
		write_error(error, error_size, "tag '%s' does not point to a commit",
			    tag_name);
		return -1;
	}

	result = repo_in_merge_bases(the_repository, tag_commit, head_commit);
	if (result < 0) {
		write_error(error, error_size,
			    "cannot check whether tag '%s' is reachable from HEAD",
			    tag_name);
		return -1;
	}
	*reachable = result;
	return 0;
}

int git_bridge_create_annotated_tag(struct git_bridge_repo *repo,
				    const char *tag_name, const char *message,
				    char *error, size_t error_size)
{
	struct ref_store *refs;
	struct object_id head_oid;
	struct object_id tag_oid;
	struct strbuf payload = STRBUF_INIT;
	struct strbuf reflog_message = STRBUF_INIT;
	char tag_ref[PATH_MAX];
	const char *resolved;
	const char *tagger;
	int result = -1;

	if (error && error_size > 0)
		error[0] = '\0';

	if (!repo_is_active(repo)) {
		write_error(error, error_size, "repository is not open");
		return -1;
	}
	if (!tag_name || tag_name[0] == '\0' || !message) {
		write_error(error, error_size, "invalid argument");
		return -1;
	}
	if (snprintf(tag_ref, sizeof(tag_ref), "%s%s", BRIDGE_TAG_PREFIX,
		     tag_name) >= (int)sizeof(tag_ref)) {
		write_error(error, error_size, "tag name is too long");
		return -1;
	}

	refs = get_main_ref_store(the_repository);
	if (!refs) {
		write_error(error, error_size,
			    "cannot access reference store");
		return -1;
	}
	if (refs_ref_exists(refs, tag_ref)) {
		write_error(error, error_size, "tag '%s' already exists",
			    tag_name);
		return -1;
	}

	resolved = refs_resolve_ref_unsafe(refs, "HEAD", RESOLVE_REF_READING,
					   &head_oid, NULL);
	if (!resolved) {
		write_error(error, error_size,
			    "cannot resolve HEAD to a commit");
		return -1;
	}

	repo_config(the_repository, git_default_config, NULL);
	tagger = git_committer_info(IDENT_STRICT);
	strbuf_addf(&payload,
		    "object %s\n"
		    "type commit\n"
		    "tag %s\n"
		    "tagger %s\n\n"
		    "%s\n",
		    oid_to_hex(&head_oid), tag_name, tagger, message);
	if (odb_write_object(the_repository->objects, payload.buf,
			     payload.len, OBJ_TAG, &tag_oid) < 0) {
		write_error(error, error_size, "cannot write tag object");
		goto cleanup;
	}
	strbuf_addf(&reflog_message, "tag %s", tag_name);
	if (refs_update_ref(refs, reflog_message.buf, tag_ref, &tag_oid, NULL,
			    0, UPDATE_REFS_QUIET_ON_ERR) != 0) {
		write_error(error, error_size, "cannot create tag '%s'",
			    tag_name);
		goto cleanup;
	}
	result = 0;

cleanup:
	strbuf_release(&reflog_message);
	strbuf_release(&payload);
	return result;
}

int git_bridge_push_tag(struct git_bridge_repo *repo, const char *remote_name,
			const char *tag_name, char *error,
			size_t error_size)
{
	struct remote *remote;
	struct strvec *urls;
	char refspec_text[PATH_MAX];
	size_t index;
	int result = -1;

	if (error && error_size > 0)
		error[0] = '\0';

	if (!repo_is_active(repo)) {
		write_error(error, error_size, "repository is not open");
		return -1;
	}
	if (!remote_name || remote_name[0] == '\0' || !tag_name ||
	    tag_name[0] == '\0') {
		write_error(error, error_size, "invalid argument");
		return -1;
	}
	if (snprintf(refspec_text, sizeof(refspec_text),
		     "%s%s:%s%s", BRIDGE_TAG_PREFIX, tag_name,
		     BRIDGE_TAG_PREFIX, tag_name) >=
	    (int)sizeof(refspec_text)) {
		write_error(error, error_size, "tag name is too long");
		return -1;
	}

	remote = remote_get(remote_name);
	if (!remote) {
		write_error(error, error_size,
			    "remote '%s' is not configured", remote_name);
		return -1;
	}
	urls = push_url_of_remote(remote);
	if (urls->nr == 0) {
		write_error(error, error_size,
			    "remote '%s' has no push URL", remote_name);
		return -1;
	}

	for (index = 0; index < (size_t)urls->nr; index++) {
		char stderr_path[PATH_MAX];
		char detail[PATH_MAX];
		int stderr_fd;
		pid_t pid;
		int status = 0;
		ssize_t count;
		int exit_status = -1;

		stderr_fd = make_stderr_file(stderr_path, sizeof(stderr_path));
		if (stderr_fd < 0) {
			write_error(error, error_size,
				    "cannot create diagnostics file: %s",
				    strerror(errno));
			return -1;
		}
		pid = fork();
		if (pid < 0) {
			close(stderr_fd);
			write_error(error, error_size, "cannot fork: %s",
				    strerror(errno));
			return -1;
		}
		if (pid == 0) {
			struct remote *child_remote;
			struct transport *transport;
			struct refspec refspec;
			unsigned int reject_reasons = 0;
			int devnull;
			int push_result;
			int disconnect_result;

			if (stderr_fd != STDERR_FILENO) {
				dup2(stderr_fd, STDERR_FILENO);
				close(stderr_fd);
			}
			devnull = open("/dev/null", O_WRONLY);
			if (devnull >= 0) {
				dup2(devnull, STDOUT_FILENO);
				close(devnull);
			}
			child_remote = remote_get(remote_name);
			if (!child_remote) {
				fprintf(stderr, "remote '%s' is not configured",
					remote_name);
				_exit(1);
			}
			transport = transport_get(child_remote,
						  urls->v[index]);
			if (!transport) {
				fprintf(stderr,
					"cannot create transport for remote '%s'",
					remote_name);
				_exit(1);
			}
			refspec_init_push(&refspec,
					  the_repository->hash_algo);
			refspec_append(&refspec, refspec_text);
			push_result = transport_push(the_repository,
						     transport, &refspec, 0,
						     &reject_reasons);
			disconnect_result = transport_disconnect(transport);
			_exit(push_result != 0 || disconnect_result != 0 ?
				      1 :
				      0);
		}
		while (waitpid(pid, &status, 0) < 0) {
			if (errno != EINTR) {
				close(stderr_fd);
				write_error(error, error_size,
					    "cannot wait for child: %s",
					    strerror(errno));
				return -1;
			}
		}
		if (WIFEXITED(status))
			exit_status = WEXITSTATUS(status);
		detail[0] = '\0';
		if (lseek(stderr_fd, 0, SEEK_SET) >= 0) {
			count = read(stderr_fd, detail, sizeof(detail) - 1);
			if (count > 0) {
				detail[count] = '\0';
				sanitize_reason(detail);
			}
		}
		close(stderr_fd);
		if (exit_status != 0) {
			if (detail[0] != '\0')
				write_error(error, error_size, "%s", detail);
			else
				write_error(error, error_size,
					    "failed to push tag '%s' to remote '%s'",
					    tag_name, remote_name);
			return -1;
		}
	}
	result = 0;
	return result;
}

void git_bridge_tags_free(struct git_bridge_tag_list *list)
{
	size_t i;

	if (!list)
		return;
	for (i = 0; i < list->count; i++)
		free(list->items[i].name);
	free(list->items);
	list->items = NULL;
	list->count = 0;
}

static void release_status(struct wt_status *status)
{
	size_t i;

	for (i = 0; i < status->change.nr; i++) {
		struct wt_status_change_data *data =
			status->change.items[i].util;
		if (!data)
			continue;
		free(data->rename_source);
		free(data);
	}
	string_list_clear(&status->change, 0);
	string_list_clear(&status->untracked, 0);
	string_list_clear(&status->ignored, 0);
	wt_status_collect_free_buffers(status);
	free(status->branch);
	clear_pathspec(&status->pathspec);
}

int git_bridge_worktree_status(struct git_bridge_repo *repo,
			       struct git_bridge_status *out, char *error,
			       size_t error_size)
{
	static const char *no_paths[] = { NULL };
	struct strbuf saved_cwd = STRBUF_INIT;
	struct wt_status status;
	struct object_id head_oid;
	const char *worktree;
	int result = 0;

	if (error && error_size > 0)
		error[0] = '\0';
	if (out)
		memset(out, 0, sizeof(*out));

	if (!repo_is_active(repo)) {
		write_error(error, error_size, "repository is not open");
		return -1;
	}
	if (!out) {
		write_error(error, error_size, "invalid argument");
		return -1;
	}

	if (is_bare_repository(the_repository) ||
	    !repo_get_work_tree(the_repository)) {
		out->is_bare = 1;
		out->collected = 1;
		return 0;
	}

	worktree = repo_get_work_tree(the_repository);
	if (strbuf_getcwd(&saved_cwd) < 0) {
		write_error(error, error_size,
			    "unable to determine current working directory");
		return -1;
	}
	if (chdir(worktree) < 0) {
		write_error(error, error_size,
			    "unable to enter worktree '%s': %s", worktree,
			    strerror(errno));
		strbuf_release(&saved_cwd);
		return -1;
	}

	prepare_repo_settings(the_repository);
	the_repository->settings.command_requires_full_index = 0;

	wt_status_prepare(the_repository, &status);
	parse_pathspec(&status.pathspec, 0, PATHSPEC_PREFER_FULL, "",
		       no_paths);

	if (repo_read_index(the_repository) < 0) {
		append_error_line(error, error_size,
				  "unable to read the index");
		result = -1;
		goto restore_cwd;
	}
	refresh_index(the_repository->index,
		      REFRESH_QUIET | REFRESH_UNMERGED,
		      &status.pathspec, NULL, NULL);

	if (repo_get_oid(the_repository, "HEAD", &head_oid))
		status.is_initial = 1;
	else
		oidcpy(&status.oid_commit, &head_oid);

	wt_status_collect(&status);

	out->tracked_changes = status.change.nr;
	out->untracked_files = status.untracked.nr;
	out->collected = 1;

restore_cwd:
	release_status(&status);
	if (chdir(saved_cwd.buf) < 0) {
		append_error_line(error, error_size,
				  "unable to restore working directory '%s': %s",
				  saved_cwd.buf, strerror(errno));
		result = -1;
	}
	strbuf_release(&saved_cwd);
	return result;
}

struct remote_collection {
	struct git_bridge_remote *items;
	size_t count;
	size_t capacity;
};

static void free_remote_collection(struct remote_collection *collection)
{
	size_t i;
	size_t j;

	for (i = 0; i < collection->count; i++) {
		free(collection->items[i].name);
		for (j = 0; j < collection->items[i].fetch_url_count; j++)
			free(collection->items[i].fetch_urls[j]);
		free(collection->items[i].fetch_urls);
	}
	free(collection->items);
	collection->items = NULL;
	collection->count = 0;
	collection->capacity = 0;
}

static int collect_remote_cb(struct remote *remote, void *cb_data)
{
	struct remote_collection *collection = cb_data;
	struct git_bridge_remote *item;
	size_t i;

	if (!remote->name)
		return 0;

	if (collection->count == collection->capacity) {
		size_t new_capacity =
			collection->capacity ? collection->capacity * 2 : 4;
		collection->items = xrealloc(collection->items,
					     new_capacity *
						     sizeof(*collection->items));
		collection->capacity = new_capacity;
	}

	item = &collection->items[collection->count];
	memset(item, 0, sizeof(*item));
	item->name = xstrdup(remote->name);
	item->fetch_url_count = remote->url.nr;
	if (remote->url.nr > 0) {
		item->fetch_urls = xmalloc(remote->url.nr *
					   sizeof(*item->fetch_urls));
		for (i = 0; i < remote->url.nr; i++)
			item->fetch_urls[i] = xstrdup(remote->url.v[i]);
	}
	collection->count++;
	return 0;
}

int git_bridge_list_remotes(struct git_bridge_repo *repo,
			    struct git_bridge_remote_list *out, char *error,
			    size_t error_size)
{
	struct remote_collection collection;

	if (error && error_size > 0)
		error[0] = '\0';
	if (out)
		memset(out, 0, sizeof(*out));

	if (!repo_is_active(repo)) {
		write_error(error, error_size, "repository is not open");
		return -1;
	}
	if (!out) {
		write_error(error, error_size, "invalid argument");
		return -1;
	}

	memset(&collection, 0, sizeof(collection));
	if (for_each_remote(collect_remote_cb, &collection) < 0) {
		write_error(error, error_size,
			    "failed to enumerate configured remotes");
		free_remote_collection(&collection);
		return -1;
	}

	out->items = collection.items;
	out->count = collection.count;
	return 0;
}

void git_bridge_remotes_free(struct git_bridge_remote_list *list)
{
	size_t i;
	size_t j;

	if (!list)
		return;
	for (i = 0; i < list->count; i++) {
		free(list->items[i].name);
		for (j = 0; j < list->items[i].fetch_url_count; j++)
			free(list->items[i].fetch_urls[j]);
		free(list->items[i].fetch_urls);
	}
	free(list->items);
	list->items = NULL;
	list->count = 0;
}

static void write_all(int fd, const void *buffer, size_t size)
{
	const char *cursor = buffer;
	size_t written = 0;

	while (written < size) {
		ssize_t count = write(fd, cursor + written, size - written);

		if (count < 0) {
			if (errno == EINTR)
				continue;
			return;
		}
		written += (size_t)count;
	}
}

static int read_all(int fd, void *buffer, size_t size)
{
	char *cursor = buffer;
	size_t received = 0;

	while (received < size) {
		ssize_t count = read(fd, cursor + received, size - received);

		if (count < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (count == 0)
			return -1;
		received += (size_t)count;
	}
	return 0;
}

static void sanitize_reason(char *text)
{
	char *cursor;

	for (cursor = text; *cursor; cursor++) {
		if (*cursor == '\n' || *cursor == '\r' || *cursor == '\t')
			*cursor = ' ';
	}
	cursor = text + strlen(text);
	while (cursor > text && cursor[-1] == ' ')
		*--cursor = '\0';
}

static int make_stderr_file(char *path, size_t path_size)
{
	const char *tmp = getenv("TMPDIR");
	int fd;

	if (!tmp || !*tmp)
		tmp = "/tmp";

	if (snprintf(path, path_size, "%s/git-bridge-remote-XXXXXX", tmp) >=
	    (int)path_size)
		return -1;

	fd = mkstemp(path);
	if (fd < 0)
		return -1;

	unlink(path);
	return fd;
}

static void emit_remote_refs(const char *remote_name, int fd)
{
	struct transport_ls_refs_options options = TRANSPORT_LS_REFS_OPTIONS_INIT;
	struct transport *transport;
	struct remote *remote;
	const struct ref *refs;
	const struct ref *ref;
	uint32_t count = 0;

	remote = remote_get(remote_name);
	if (!remote) {
		fprintf(stderr, "remote '%s' is not configured\n", remote_name);
		return;
	}

	transport = transport_get(remote, NULL);
	if (!transport) {
		fprintf(stderr, "cannot create transport for remote '%s'\n",
			remote_name);
		return;
	}

	refs = transport_get_remote_refs(transport, &options);
	if (!refs) {
		fprintf(stderr, "remote '%s' did not advertise any refs\n",
			remote_name);
		transport_disconnect(transport);
		transport_ls_refs_options_release(&options);
		return;
	}

	for (ref = refs; ref; ref = ref->next) {
		if (!is_null_oid(&ref->old_oid))
			count++;
	}

	write_all(fd, &count, sizeof(count));
	for (ref = refs; ref; ref = ref->next) {
		uint32_t name_length;
		char oid_hex[GIT_BRIDGE_OID_HEX_SIZE];

		if (is_null_oid(&ref->old_oid))
			continue;
		name_length = (uint32_t)strlen(ref->name);
		memset(oid_hex, 0, sizeof(oid_hex));
		oid_to_hex_r(oid_hex, &ref->old_oid);
		write_all(fd, &name_length, sizeof(name_length));
		write_all(fd, ref->name, name_length);
		write_all(fd, oid_hex, sizeof(oid_hex));
	}

	transport_disconnect(transport);
	transport_ls_refs_options_release(&options);
}

static void free_remote_refs_partial(struct git_bridge_remote_refs *refs,
				     size_t parsed)
{
	size_t i;

	for (i = 0; i < parsed; i++)
		free(refs->items[i].name);
	free(refs->items);
	refs->items = NULL;
	refs->count = 0;
}

static int read_remote_refs_protocol(int fd,
				     struct git_bridge_remote_refs *out)
{
	uint32_t count = 0;
	struct git_bridge_remote_refs parsed;
	size_t index;

	memset(&parsed, 0, sizeof(parsed));
	if (read_all(fd, &count, sizeof(count)) < 0)
		return -1;
	if (count > BRIDGE_MAX_REMOTE_REFS)
		return -1;

	if (count > 0) {
		parsed.items = calloc(count, sizeof(*parsed.items));
		if (!parsed.items)
			return -1;
	}

	for (index = 0; index < count; index++) {
		uint32_t name_length = 0;
		char *name;
		char oid_hex[GIT_BRIDGE_OID_HEX_SIZE];

		if (read_all(fd, &name_length, sizeof(name_length)) < 0)
			goto fail;
		if (name_length == 0 || name_length > BRIDGE_MAX_REF_NAME)
			goto fail;
		name = malloc((size_t)name_length + 1);
		if (!name)
			goto fail;
		if (read_all(fd, name, name_length) < 0) {
			free(name);
			goto fail;
		}
		name[name_length] = '\0';
		if (read_all(fd, oid_hex, sizeof(oid_hex)) < 0) {
			free(name);
			goto fail;
		}
		oid_hex[sizeof(oid_hex) - 1] = '\0';
		parsed.items[parsed.count].name = name;
		memcpy(parsed.items[parsed.count].oid, oid_hex,
		       sizeof(oid_hex));
		parsed.count++;
	}

	out->items = parsed.items;
	out->count = parsed.count;
	return 0;

fail:
	free_remote_refs_partial(&parsed, parsed.count);
	return -1;
}

int git_bridge_query_remote_refs(struct git_bridge_repo *repo,
				 const char *remote_name,
				 struct git_bridge_remote_refs *out,
				 char *error, size_t error_size)
{
	char stderr_path[PATH_MAX];
	struct git_bridge_remote_refs parsed;
	int result_pipe[2];
	int stderr_fd;
	pid_t pid;
	int status;
	ssize_t count;
	int exit_status = -1;
	int protocol_ok = 0;

	if (error && error_size > 0)
		error[0] = '\0';
	if (out)
		memset(out, 0, sizeof(*out));
	memset(&parsed, 0, sizeof(parsed));

	if (!repo_is_active(repo)) {
		write_error(error, error_size, "repository is not open");
		return -1;
	}
	if (!out || !remote_name || remote_name[0] == '\0') {
		write_error(error, error_size, "invalid argument");
		return -1;
	}

	stderr_fd = make_stderr_file(stderr_path, sizeof(stderr_path));
	if (stderr_fd < 0) {
		write_error(error, error_size,
			    "cannot create diagnostics file: %s",
			    strerror(errno));
		return -1;
	}

	if (pipe(result_pipe) < 0) {
		close(stderr_fd);
		write_error(error, error_size, "cannot create pipe: %s",
			    strerror(errno));
		return -1;
	}

	pid = fork();
	if (pid < 0) {
		close(result_pipe[0]);
		close(result_pipe[1]);
		close(stderr_fd);
		write_error(error, error_size, "cannot fork: %s",
			    strerror(errno));
		return -1;
	}

	if (pid == 0) {
		int devnull;

		close(result_pipe[0]);
		if (stderr_fd != STDERR_FILENO) {
			dup2(stderr_fd, STDERR_FILENO);
			close(stderr_fd);
		}
		devnull = open("/dev/null", O_WRONLY);
		if (devnull >= 0) {
			dup2(devnull, STDOUT_FILENO);
			close(devnull);
		}

		emit_remote_refs(remote_name, result_pipe[1]);
		close(result_pipe[1]);
		_exit(0);
	}

	close(result_pipe[1]);
	if (read_remote_refs_protocol(result_pipe[0], &parsed) == 0)
		protocol_ok = 1;
	close(result_pipe[0]);

	if (waitpid(pid, &status, 0) < 0) {
		close(stderr_fd);
		free_remote_refs_partial(&parsed, parsed.count);
		write_error(error, error_size, "cannot wait for child: %s",
			    strerror(errno));
		return -1;
	}
	if (WIFEXITED(status))
		exit_status = WEXITSTATUS(status);

	if (lseek(stderr_fd, 0, SEEK_SET) >= 0 && error && error_size > 0) {
		count = read(stderr_fd, error, error_size - 1);
		if (count < 0)
			count = 0;
		error[count] = '\0';
		sanitize_reason(error);
	}
	close(stderr_fd);

	if (exit_status != 0 || !protocol_ok) {
		free_remote_refs_partial(&parsed, parsed.count);
		if (!error || error_size == 0 || error[0] == '\0') {
			if (exit_status >= 0)
				write_error(error, error_size,
					    "remote query exited with status %d",
					    exit_status);
			else
				write_error(error, error_size,
					    "remote query was terminated by a signal");
		}
		return -1;
	}

	out->items = parsed.items;
	out->count = parsed.count;
	return 0;
}

void git_bridge_remote_refs_free(struct git_bridge_remote_refs *refs)
{
	if (!refs)
		return;
	free_remote_refs_partial(refs, refs->count);
}
