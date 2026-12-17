"""Shared compile options for Git sources and the current-repo Git bridge.

The generated @git targets and the main-repository bridge must compile Git code
with identical defines, include behavior, and ABI. Keeping the list in the main
repository lets both the module extension and root BUILD.bazel load one source
of truth.
"""

GIT_COMMON_COPTS = [
    "-std=gnu99",
    "-fno-strict-aliasing",
    "-D_GNU_SOURCE",
    "-DHAVE_ALLOCA_H",
    "-DHAVE_PATHS_H",
    "-DHAVE_DEV_TTY",
    "-DHAVE_CLOCK_GETTIME",
    "-DHAVE_CLOCK_MONOTONIC",
    "-DHAVE_SYNC_FILE_RANGE",
    "-DHAVE_GETDELIM",
    "-DHAVE_GETRANDOM",
    "-DHAVE_SYSINFO",
    "-DHAVE_PLATFORM_PROCINFO",
    '-DPROCFS_EXECUTABLE_PATH=\\"/proc/self/exe\\"',
    "-DFREAD_READS_DIRECTORIES",
    "-DNO_STRLCPY",
    "-DNO_GETTEXT",
    "-DNO_ICONV",
    "-DNO_PERL",
    "-DNO_PTHREADS",
    "-DNO_PYTHON",
    "-DNO_REGEX=NeedsStartEnd",
    "-DNO_RUST",
    "-DNO_TCLTK",
    "-DNO_UNIX_SOCKETS",
    "-DSHA1_DC",
    "-DSHA256_BLK",
    "-DSHA1DC_NO_STANDARD_INCLUDES",
    "-DSHA1DC_INIT_SAFE_HASH_DEFAULT=0",
    '-DSHA1DC_CUSTOM_INCLUDE_SHA1_C=\\"git-compat-util.h\\"',
    '-DSHA1DC_CUSTOM_INCLUDE_UBC_CHECK_C=\\"git-compat-util.h\\"',
    '-DGIT_EXEC_PATH=\\"/bin\\"',
    '-DGIT_LOCALE_PATH=\\"/usr/share/locale\\"',
    '-DBINDIR=\\"/bin\\"',
    '-DFALLBACK_RUNTIME_PREFIX=\\"/usr\\"',
    '-DDEFAULT_GIT_TEMPLATE_DIR=\\"/usr/share/git-core/templates\\"',
    '-DETC_GITCONFIG=\\"/etc/gitconfig\\"',
    '-DETC_GITATTRIBUTES=\\"/etc/gitattributes\\"',
    '-DGIT_HTML_PATH=\\"/usr/share/doc/git-doc\\"',
    '-DGIT_MAN_PATH=\\"/usr/share/man\\"',
    '-DGIT_INFO_PATH=\\"/usr/share/info\\"',
    '-DGIT_HOST_CPU=\\"aarch64\\"',
    '-DPAGER_ENV=\\"LESS=FRX\\"',
]
