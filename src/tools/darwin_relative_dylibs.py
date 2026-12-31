#!/usr/bin/env python3

# On darwin, meson always rewrites shared library install names
# (LC_ID_DYLIB) and their dependents' load commands to absolute paths
# at install time (see mesonbuild/scripts/depfixer.py fix_darwin()),
# regardless of install_rpath.  That's fine for a "real" install, but
# it means every install, including the tmp_install tree "meson test"
# runs against before the library is installed, depends on
# DYLD_LIBRARY_PATH to find our own libpq/libecpg/etc. dylibs.
#
# That is a problem under macOS System Integrity Protection (SIP).
# SIP marks system binaries like /bin/sh as "restricted", and dyld
# unconditionally strips DYLD_* environment variables whenever such a
# binary is exec'd, regardless of who set them.  pg_ctl, initdb, and
# pg_regress all launch the server via system(), which always goes
# through /bin/sh, so DYLD_LIBRARY_PATH set by the test harness never
# reaches the actual postgres/psql/etc. binaries once SIP is enabled.
# This effectively requires SIP to be turned off just to run the test
# suite without installing.
#
# This script runs after the build system's own install step and
# rewrites the files named on the command line, all of which link
# against our own dylibs, to reference them as @rpath/<name>, with an
# @loader_path-based rpath added to each consumer.  This makes the
# installation self-contained and relocatable, so that we can have a
# tmp_install anywhere without needing DYLD_LIBRARY_PATH at all.
# Furthermore, having a relocatable installation is also useful as a
# feature in its own right.
#
# The dylibs' own LC_ID_DYLIB is deliberately left at the absolute
# $libdir/<name> that the build baked in.  This is required to make
# third-party programs linking against libpq work.  The linker copies
# a dylib's id into the load command of whatever links against it, so
# the id is what third-party programs use to find libpq at runtime.
# Our own binaries don't depend on the id, because their load commands
# are pointed at @rpath explicitly.
#
# Run as a meson install script: --libdir and --dir are installation
# directory options as get_option() returns them, i.e., relative to
# the prefix, or absolute if outside of it, and the files are meson
# build targets, which meson hands us as paths relative to the build
# directory.  Only their base name is used.
#
# It can also be run outside of meson install, by passing --prefix and
# setting DESTDIR as needed.  This is used for programs that are only
# copied into the temporary installation for testing.  Those come
# straight from the build tree, which already references our libraries
# via @rpath, so they only need the rpath added.

import argparse
import os
import re
import subprocess
import sys


def load_commands(path):
    """otool -l output, parsed into a list of (cmd, value) pairs, where value
    is the path for LC_RPATH/LC_ID_DYLIB/LC_LOAD_DYLIB commands."""
    try:
        out = subprocess.run(
            ["otool", "-l", path],
            check=True,
            stdout=subprocess.PIPE,
            universal_newlines=True,
        ).stdout
    except (OSError, subprocess.CalledProcessError) as e:
        sys.exit(f"otool -l {path} failed: {e}")

    # The value is printed as '<keyword> <path> (offset N)'.  Note
    # that paths might contain spaces, so we have to anchor on the
    # trailing "offset".
    cmds = []
    current = ""
    for line in out.splitlines():
        line = line.strip()
        m = re.match(r"cmd (\S+)$", line)
        if m:
            current = m.group(1)
            continue
        keyword = "path" if current == "LC_RPATH" else "name"
        if current in ("LC_RPATH", "LC_ID_DYLIB", "LC_LOAD_DYLIB"):
            m = re.match(rf"{keyword} (.*) \(offset \d+\)$", line)
            if m:
                cmds.append((current, m.group(1)))
    return cmds


def is_ours(name, libs):
    """Is this the file name of one of the shared libraries we install?
    Matches both libpq.dylib and the versioned libpq.5.dylib."""
    if not name.endswith(".dylib"):
        return False
    stem = name[: -len(".dylib")]
    return stem.split(".", 1)[0] in libs


def loader_relative_rpath(from_dir, to_dir):
    rel = os.path.relpath(to_dir, from_dir)
    return "@loader_path" if rel == "." else os.path.join("@loader_path", rel)


def run_install_name_tool(args, path):
    try:
        subprocess.run(["install_name_tool"] + args + [path], check=True)
    except (OSError, subprocess.CalledProcessError) as e:
        sys.exit(f"install_name_tool failed for {path}: {e}")


def fixup(path, plain_libdir, libdir, libs):
    """Point one installed file's references to our shared libraries at
    @rpath, and add an rpath that finds them relative to the file itself."""
    # The file not being there is not an error: an install narrowed down
    # with meson's --tags installs only some of what the build system knows
    # about.
    if not os.path.isfile(path):
        return

    cmds = load_commands(path)

    # The references we are hunting for are the absolute ones the
    # build baked into our libraries' LC_ID_DYLIB and hence into every
    # consumer's LC_LOAD_DYLIB, i.e. plain_libdir + the library's file
    # name.  Note that a universal binary reports its load commands
    # once per architecture; install_name_tool would accept the
    # resulting duplicate -change arguments, but there is no point in
    # them.
    changes = []
    uses_rpath = False
    for cmd, value in cmds:
        if cmd != "LC_LOAD_DYLIB" or value in changes:
            continue
        head, name = os.path.split(value)
        if not is_ours(name, libs):
            continue
        if head == plain_libdir:
            changes.append(value)
        elif head == "@rpath":
            uses_rpath = True

    if not changes and not uses_rpath:
        return

    tool_args = []
    for value in changes:
        tool_args += ["-change", value, "@rpath/" + os.path.basename(value)]

    # Our rpath has to come first, so that an unrelated copy of one of
    # our libraries in some other rpath directory doesn't get picked up
    # instead.  install_name_tool can only append, so if there are
    # other rpaths, remove them and add them back after ours.  That
    # takes two calls, because it doesn't accept removing and adding
    # the same rpath in one.
    needed_rpath = loader_relative_rpath(os.path.dirname(path), libdir)
    rpaths = list(dict.fromkeys(v for c, v in cmds if c == "LC_RPATH"))
    if rpaths[:1] != [needed_rpath]:
        delete_args = []
        for value in rpaths:
            delete_args += ["-delete_rpath", value]
        if delete_args:
            run_install_name_tool(delete_args, path)

        tool_args += ["-add_rpath", needed_rpath]
        for value in rpaths:
            if value != needed_rpath:
                tool_args += ["-add_rpath", value]

    if tool_args:
        run_install_name_tool(tool_args, path)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument(
        "--prefix",
        default=os.environ.get("MESON_INSTALL_PREFIX"),
        help="installation prefix (default: from meson install)",
    )
    parser.add_argument(
        "--libdir",
        required=True,
        help="lib installation directory",
    )
    parser.add_argument(
        "--dir",
        required=True,
        dest="install_dir",
        metavar="DIR",
        help="directory the files to adjust were installed into",
    )
    parser.add_argument(
        "--lib",
        required=True,
        action="append",
        dest="libs",
        metavar="NAME",
        help="name of one of our shared libraries that the files to adjust "
        "link against, without version suffix or extension (e.g. libpq); "
        "repeat for each one",
    )
    parser.add_argument(
        "files",
        nargs="+",
        metavar="FILE",
        help="file to adjust, in the directory named by --dir; only its "
        "base name is used, so that a meson build target can be passed "
        "as is",
    )
    args = parser.parse_args()

    # libdir is where we actually look for files on disk
    # (DESTDIR-prefixed, so it works against tmp_install as well as a
    # real install).  plain_libdir is libdir *without* DESTDIR, the
    # path that was actually baked into LC_ID_DYLIB/LC_LOAD_DYLIB at
    # build/relink time, since DESTDIR is not baked into a binary.
    #
    # The directories are first made absolute by joining them to the
    # prefix (which leaves one that is already absolute, because it is
    # outside the prefix, as is), and DESTDIR is put in front of that
    # afterwards, the same way meson itself does it (see
    # destdir_join() in mesonbuild/scripts/__init__.py).

    prefix = args.prefix
    if prefix is None:
        sys.exit("darwin_relative_dylibs.py: --prefix is required when not "
                 "running as a meson install script")
    destdir = os.environ.get("DESTDIR", "")

    def with_destdir(path):
        return destdir + path if destdir else path

    plain_libdir = os.path.join(prefix, args.libdir)
    libdir = with_destdir(plain_libdir)
    install_dir = with_destdir(os.path.join(prefix, args.install_dir))

    for name in args.files:
        fixup(path=os.path.join(install_dir, os.path.basename(name)),
              plain_libdir=plain_libdir, libdir=libdir, libs=args.libs)


if __name__ == "__main__":
    main()
