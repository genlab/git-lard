git-lard
========

This is a native rewrite of [git-fat](https://github.com/jedbrown/git-fat)
utility. In short, it is used to keep large binary files out of git
repositories. For a more detailed description consult git-fat documentation.

git-lard vs git-fat
-------------------

The main downside of git-fat is its speed. Initial checkout of a couple
thousand binary files can take hours, especially on Windows machines. git-fat
is written in python and interacts with git using git's command line
interface. This requires spawning multiple processes and parsing text data
sent through pipes.

In contrast, git-lard is written in C/C++ and can use git internal structures
to get the needed data without any unnecessary processing. All is done in a
single process. The only external binary being run is rsync.

The aforementioned initial checkout takes only a few seconds in git-lard, the
limiting factor being I/O throughput.

For example, pulling a fresh clone with 2,000 fat files of 50 KB each from a
local rsync store took about 0.3 s with git-lard versus 6.5 minutes with
git-fat (measured with a Python 3 port of git-fat on Linux; most of git-fat's
time goes into starting processes, so the original behaves similarly).

Compatibility with git-fat
--------------------------

git-lard is a drop-in replacement and works with existing git-fat
repositories:

* Same placeholder format in git (`#$# git-fat <sha1> <size>`), including the
  legacy format without the size (written when `GIT_FAT_VERSION=1` is set).
* Same object store (`.git/fat/objects`) and the same `.gitfat` configuration
  (`rsync.remote`, `rsync.sshuser`, `rsync.sshport`, `rsync.options`).
* Same git filter configuration (`filter.fat.clean` / `filter.fat.smudge`
  calling `git-fat`), which is why the binary is installed as `git-fat`.

Building and installing
-----------------------

Requirements: a C/C++ compiler, make, OpenSSL and zlib development files, and
rsync. On Ubuntu/Debian: `apt install build-essential libssl-dev zlib1g-dev rsync`.
See README.macos and README.cygwin for macOS and Windows (Cygwin).

    git submodule update --init
    cd build
    make release

Copy the resulting `git-lard` binary somewhere in your `$PATH` **as `git-fat`**
(e.g. `/usr/local/bin/git-fat`), replacing the Python script.

Commands
--------

Use it exactly like git-fat, e.g. `git fat pull`.

* `init [-r]` - configure the git filters (`-r` also in submodules).
* `pull [--all | --history | <rev>] [--recurse-submodules] [-- <paths>...]` -
  fetch missing fat objects and restore files. By default only files in the
  current directory are considered. `--all` fetches objects referenced by any
  ref, `--history` objects in the history of HEAD, `<rev>` objects in that
  commit. Paths after `--` restrict which files are pulled (ignored with
  `--all`, as in git-fat).
* `push [--all]` - upload fat objects referenced by HEAD (or by all refs).
* `checkout` - restore files whose objects are present locally.
* `status [--all]` - list orphan (missing) and garbage (unreferenced) objects.
* `gc` - delete unreferenced objects from `.git/fat/objects`.
* `verify` - check that stored objects match their hashes.
* `find <bytes>` - list paths in history with blobs larger than the given size.
* `index-filter <filelist> [--manage-gitattributes]` - convert existing history
  to fat files, used with
  `git filter-branch --index-filter 'git fat index-filter <filelist>' --tag-name-filter cat -- --all`.
* `submodule init|update [-r] [-i]` - run init or pull in submodules.

Recent changes
--------------

* **Fixed: files not restored during git checkout on Linux.** The Linux
  copy-on-write code expected a seekable input, but git feeds filters through
  pipes, so the placeholder was always written instead of the file during
  `git checkout`, `git reset`, `git stash` and similar. Filters now read their
  input sequentially on all platforms; copy-on-write (`copy_file_range`) is
  used only when both sides are regular files, including when `pull` and
  `checkout` restore files.
* **Fixed: adding large files used memory equal to the file size.** The clean
  filter now streams the data into a temporary file in `.git/fat/objects` while
  hashing it, then sets read-only permissions and renames it into place, as
  git-fat does. Memory use is constant, an interrupted add cannot leave a
  truncated object under a valid name, and write errors make the filter fail.
* **Legacy placeholders** (`GIT_FAT_VERSION=1`, no size field) are now
  recognised everywhere, and written when `GIT_FAT_VERSION=1` is set.
  Placeholders are validated more strictly.
* **`pull -- <paths>`** now honours the paths (they were ignored).
* **`find` and `index-filter`** are now implemented (they printed `TODO`).
  `find` uses git-fat's output format; paths with the same maximum size are
  listed alphabetically (git-fat's order for those varies). `index-filter` rewrites history, so try it on a copy of the repository
  first.
* **`pull` and `checkout` now exit with an error when a file cannot be
  restored.** The cached object is checked (regular file, expected size)
  before the working tree file is touched, so a damaged object no longer
  leaves an empty file behind. Files are restored into a temporary file that
  replaces the placeholder only after it was written and closed successfully,
  so a failed copy (e.g. disk full) leaves the placeholder untouched. The
  remaining files are still restored.
* **Restoring from a damaged object now fails** instead of silently writing a
  truncated file; the error suggests `git fat verify`.
* **`index-filter` streams historical blobs** instead of loading each one into
  memory, so converting multi-GB files uses only a few MB of memory.
* **`index-filter --manage-gitattributes`** never converts `.gitattributes`
  files, and writes rules that match exactly the listed paths: paths with
  whitespace or quotes are written C-style quoted (`"img/a b.png"`) and glob
  characters are escaped (`img/star\*.png`). Plain paths are written as before.
* **The size field of placeholders is validated strictly**, so only exactly
  what git-fat and git-lard write is recognised as a placeholder.
