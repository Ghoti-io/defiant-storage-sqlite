# Ghoti.io Defiant Storage SQLite

Keeps [Defiant Storage](https://github.com/Ghoti-io/defiant-storage) data in SQLite
files. You give it a directory, and each site gets a database file of its own.
There is no server to run.

It is written in C17, works from C++, and is part of the
[Ghoti.io suite](https://github.com/Ghoti-io/suite).

> **Early development.** Do not use Defiant for anything real yet. Its API and
> the way it stores data can still change.

## A first look

This program, `visits.c`, counts how often it has been run:

```c
#include <ghoti.io/defiant-storage-sqlite/defiant-storage-sqlite.h>
#include <ghoti.io/defiant-storage/defiant-storage.h>
#include <stdio.h>

int main(void) {
  // "data" is a directory, and it has to exist already.
  GDEFSTOR_Store * store = NULL;
  if (gdefssqlite_model_store_create("data", NULL, NULL, NULL, &store)
      != GDEFSSQLITE_OK) {
    fprintf(stderr, "could not open the store\n");
    return 1;
  }

  // Take the next number and store it, in one write.
  GDEFSTOR_Write * write = NULL;
  uint64_t visits = 0;
  int ok = 0;
  if (gdefstor_write_begin(store, "site-a", 6, NULL, &write) == GDEFSTOR_OK) {
    if (gdefstor_counter_next(write, "visits", 6, &visits) == GDEFSTOR_OK) {
      ok = gdefstor_write_commit(write) == GDEFSTOR_OK;
    }
    else {
      gdefstor_write_abort(write);
    }
  }
  if (ok) {
    printf("visit number %d\n", (int)visits);
  }
  else {
    fprintf(stderr, "could not count the visit\n");
  }

  gdefstor_store_destroy(store);
  return ok ? 0 : 1;
}
```

Create the directory with `mkdir data` and run the program twice. The count is
still there the second time:

```
visit number 1
visit number 2
```

## How the Defiant libraries fit together

Defiant is a self-hosted framework: software for building websites and
applications that you run on your own server. It looks after accounts,
permissions, content with its full history, page templates and add-on modules.
One installation can hold several separate sites, and keeps their data apart. The
web is its first front end.

It is split into libraries, each building on the ones below it:

| If you want to... | Start with |
| --- | --- |
| Run a Defiant site, or see what it does | [Defiant Web](https://github.com/Ghoti-io/defiant-web) |
| Work with accounts, permissions, content and templates from C | [Defiant Core](https://github.com/Ghoti-io/defiant-core) |
| Store content with its history, without the rest of the framework | [Defiant Storage](https://github.com/Ghoti-io/defiant-storage), plus one of the next three |
| ...in memory, for tests | [Defiant Storage Memory](https://github.com/Ghoti-io/defiant-storage-memory) |
| ...in SQLite files | [Defiant Storage SQLite](https://github.com/Ghoti-io/defiant-storage-sqlite) |
| ...in PostgreSQL | [Defiant Storage Postgres](https://github.com/Ghoti-io/defiant-storage-postgres) |
| Add support for another SQL database | [Defiant Storage SQL](https://github.com/Ghoti-io/defiant-storage-sql) |
| Check that a page does not reveal internal ids | [Defiant Test](https://github.com/Ghoti-io/defiant-test) |

[Vendor SQLite](https://github.com/Ghoti-io/vendor-sqlite) is SQLite itself, packaged to build with the
rest. If you are new here, start with Defiant Web.

## Get it

Defiant Storage SQLite comes with the Ghoti.io suite. Follow the
[suite's instructions](https://github.com/Ghoti-io/suite) to build and install
the libraries, then compile your program with:

```bash
cc -o visits visits.c $(pkg-config --cflags --libs ghoti.io-defiant-storage-sqlite-0)
```

The suite's "Use a library in your program" section covers the setup this
command needs.

## What's in the box

It is all in [`model.h`](include/ghoti.io/defiant-storage-sqlite/model.h):

| I want to... | Function |
| --- | --- |
| Open a store for content | `gdefssqlite_model_store_create()` |
| Open a store for encryption keys | `gdefssqlite_keystore_create()` |
| Change timeouts, caches or how hard it syncs | `gdefssqlite_model_options_default()`, then edit the fields |

Everything after that is
[Defiant Storage](https://github.com/Ghoti-io/defiant-storage): use its functions to
read and write.

## Good to know

- **The directory has to exist.** A missing one shows up as an error on the first
  write, not when you open the store.
- **Don't look for the site's name in the file names.** They are the name in
  hexadecimal: `site-a` is `736974652d61.db`.
- **A commit is safe on disk when it returns.** That is the default, and it costs
  some speed. `GDEFSSQLITE_SYNC_OFF` is for tests.
- **Other programs can write to the same file.** A write waits up to 5 seconds for
  its turn, then gives `GDEFSTOR_ERR_BUSY`.
- **Files it doesn't recognize are left alone.** It refuses them and prints why, or
  tells your `on_refusal` function.
- **Keep the key store in a separate directory**, so that you can back up keys
  apart from the data they unlock.
- **Use a store from one thread at a time.**

## Learn more

[The SQLite guide](documentation/sqlite.md) covers the files, the SQLite settings
it uses and what it refuses. For the full reference, run `make docs` and open
`docs/html/index.html`.

## Platforms and status

Defiant Storage SQLite has not had its first release, so its API and its files can
still change. It supports everything in the Defiant Storage interface.

| Platform | State |
| --- | --- |
| Linux | The main platform |
| Windows | Cross-built with MinGW and tested under Wine, not on Windows itself |
| macOS | Not tested |

## Working on Defiant Storage SQLite

It needs [Defiant Storage](https://github.com/Ghoti-io/defiant-storage),
[Defiant Storage SQL](https://github.com/Ghoti-io/defiant-storage-sql) (which writes the SQL)
and [Vendor SQLite](https://github.com/Ghoti-io/vendor-sqlite) (SQLite itself). The tests compare
its answers with [Defiant Storage Memory](https://github.com/Ghoti-io/defiant-storage-memory). The suite installs them for you. The
tests also need [GoogleTest](https://github.com/google/googletest).

From the directory that holds `suite/` and `libs/`, after a local install:

```bash
export PKG_CONFIG_PATH="$PWD/.local/share/pkgconfig"
make -C libs/defiant-storage-sqlite test PREFIX="$PWD/.local"
```

| Command | What it does |
| --- | --- |
| `make test` | Runs the tests and the other checks |
| `make test-asan` | Runs the tests with memory and undefined-behavior checks |
| `make test-valgrind` | Runs the tests under Valgrind (Linux only) |
| `make docs` | Builds the reference manual |

## License

LGPL-3.0-only. See [COPYING.LESSER](COPYING.LESSER), and [COPYING](COPYING) for
the GPL text it builds on.

Contributions are not being accepted at this time.
[CONTRIBUTING.md](CONTRIBUTING.md) says what helps instead.
