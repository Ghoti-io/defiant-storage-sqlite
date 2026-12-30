/*
 * SPDX-License-Identifier: LGPL-3.0-only
 *
 * Copyright (C) 2026 Corey Pennycuff
 *
 * This file is part of Ghoti.io Defiant Storage SQLite.
 *
 * Ghoti.io Defiant Storage SQLite is free software: you can redistribute it
 * and/or modify it under the terms of the GNU Lesser General Public License
 * version 3 as published by the Free Software Foundation.
 *
 * Ghoti.io Defiant Storage SQLite is distributed in the hope that it will be
 * useful, but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU Lesser
 * General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

/**
 * @file
 *
 * The migration corpus gate. The SQL layout is at version 1 (AD-34), and
 * what a declaration adds to it (a field, a group's column, a type, an
 * index) is a recorded step taken on stores that already hold data.
 * tests/corpus/schema_1.sql is such a store, written by this layout and
 * committed as SQL text: the snapshot fixture's
 * tenant (two types, groups, multiples, a personal field with blind rows, a
 * retired field, two languages, drafts, records, counters, the outbox). The
 * gate opens it as it is and requires every row back, then takes steps on it
 * (fields added to both types, a group gaining a column, a new type with a
 * blind table, indexes built) and requires that no row it held was lost.
 *
 * GDEFSSQLITE_WRITE_CORPUS=<dir> writes the corpus there instead of running
 * the tests (schema_1.sql, schema_1.truth, schema_1.current). Until the first
 * release version 1 changes in place (AD-34), and the corpus is written again
 * whenever it does; from then on it is written once per version.
 */

#include <gtest/gtest.h>

#include <ghoti.io/defiant-storage/defiant-storage.h>
#include <ghoti.io/defiant-storage-sqlite/defiant-storage-sqlite.h>

#include "snapshot_fixture.inc"
#include "tmpdir.h"

#include <sqlite3.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#ifndef GDEFSSQLITE_TEST_CORPUS
#error GDEFSSQLITE_TEST_CORPUS is set by the Makefile
#endif

namespace {

const char kTenant[] = "t1";
/* "t1" as model.h names its file. */
const char kFile[] = "7431.db";

std::string Corpus(const char * name) {
  return std::string(GDEFSSQLITE_TEST_CORPUS) + "/" + name;
}

std::string ReadAll(const std::string & path) {
  std::ifstream in(path, std::ios::binary);
  std::stringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

void WriteAll(const std::string & path, const std::string & text) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out << text;
}

void Refused(void *, int result, const char * text, size_t len) {
  ADD_FAILURE() << "the store was refused (" << result << "): "
                << std::string(text, len);
}

GDEFSTOR_Store * Open(const std::string & dir) {
  GDEFSSQLITE_ModelOptions opts;
  gdefssqlite_model_options_default(&opts);
  opts.on_refusal = Refused;
  opts.synchronous = GDEFSSQLITE_SYNC_OFF;
  GDEFSTOR_Store * store = nullptr;
  EXPECT_EQ(GDEFSSQLITE_OK, gdefssqlite_model_store_create(dir.c_str(), &opts,
      nullptr, nullptr, &store));
  return store;
}

struct Dir {
  std::string path = MakeTempDir("gdefssqlite-migration-");
  ~Dir() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
  std::string File() const { return path + "/" + kFile; }
};

struct Db {
  sqlite3 * db = nullptr;
  explicit Db(const std::string & path) {
    EXPECT_EQ(SQLITE_OK, sqlite3_open_v2(path.c_str(), &db,
        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr));
  }
  ~Db() { sqlite3_close_v2(db); }
  std::vector<std::string> Column(const std::string & sql) {
    std::vector<std::string> out;
    sqlite3_stmt * st = nullptr;
    EXPECT_EQ(SQLITE_OK, sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr))
        << sqlite3_errmsg(db) << " in " << sql;
    while (st != nullptr && sqlite3_step(st) == SQLITE_ROW) {
      const unsigned char * t = sqlite3_column_text(st, 0);
      out.push_back(t == nullptr ? std::string() : std::string((const char *)t));
    }
    sqlite3_finalize(st);
    return out;
  }
};

std::string Quote(const std::string & ident) {
  std::string out = "\"";
  for (char ch : ident) {
    out += ch == '"' ? std::string("\"\"") : std::string(1, ch);
  }
  return out + "\"";
}

std::string Hex(const void * p, size_t n) {
  static const char * digits = "0123456789abcdef";
  const unsigned char * b = (const unsigned char *)p;
  std::string out;
  for (size_t i = 0; i < n; i++) {
    out += digits[b[i] >> 4];
    out += digits[b[i] & 15];
  }
  return out;
}

/* One value as an SQL literal of the same storage class and bytes. */
std::string Literal(sqlite3_stmt * st, int i) {
  char buf[64];
  switch (sqlite3_column_type(st, i)) {
  case SQLITE_INTEGER:
    std::snprintf(buf, sizeof buf, "%lld", (long long)sqlite3_column_int64(st, i));
    return buf;
  case SQLITE_FLOAT:
    /* An exponent keeps it REAL in any column, and 17 digits exact. */
    std::snprintf(buf, sizeof buf, "%.17e", sqlite3_column_double(st, i));
    return buf;
  case SQLITE_TEXT: {
    const unsigned char * t = sqlite3_column_text(st, i);
    int n = sqlite3_column_bytes(st, i);
    bool plain = true;
    for (int k = 0; k < n; k++) {
      plain = plain && t[k] >= 0x20 && t[k] < 0x7f && t[k] != '\'';
    }
    if (plain) {
      return "'" + std::string((const char *)t, (size_t)n) + "'";
    }
    return "CAST(X'" + Hex(t, (size_t)n) + "' AS TEXT)";
  }
  case SQLITE_BLOB:
    return "X'" + Hex(sqlite3_column_blob(st, i),
        (size_t)sqlite3_column_bytes(st, i)) + "'";
  default:
    return "NULL";
  }
}

/* The whole file as SQL text: every table and index in the order SQLite made
 * them, then every row of every table in its own order. */
std::string DumpSql(const std::string & path) {
  Db d(path);
  std::string out =
      "-- defiant-storage-sqlite migration corpus: a store at SQL schema\n"
      "-- version 1, written by that layout (tests/test_migration.cpp,\n"
      "-- GDEFSSQLITE_WRITE_CORPUS). Rewritten only when version 1 changes.\n"
      "BEGIN;\n";
  std::vector<std::pair<std::string, std::string>> tables;
  sqlite3_stmt * st = nullptr;
  EXPECT_EQ(SQLITE_OK, sqlite3_prepare_v2(d.db,
      "SELECT type, name, sql FROM sqlite_schema WHERE sql IS NOT NULL AND "
      "name NOT LIKE 'sqlite\\_%' ESCAPE '\\' ORDER BY rowid", -1, &st,
      nullptr));
  while (st != nullptr && sqlite3_step(st) == SQLITE_ROW) {
    std::string type = (const char *)sqlite3_column_text(st, 0);
    std::string name = (const char *)sqlite3_column_text(st, 1);
    out += std::string((const char *)sqlite3_column_text(st, 2)) + ";\n";
    if (type == "table") {
      tables.emplace_back(name, type);
    }
  }
  sqlite3_finalize(st);
  for (const auto & t : tables) {
    std::string sql = "SELECT * FROM " + Quote(t.first);
    st = nullptr;
    EXPECT_EQ(SQLITE_OK, sqlite3_prepare_v2(d.db, sql.c_str(), -1, &st,
        nullptr));
    while (st != nullptr && sqlite3_step(st) == SQLITE_ROW) {
      out += "INSERT INTO " + Quote(t.first) + " VALUES(";
      for (int i = 0; i < sqlite3_column_count(st); i++) {
        out += (i == 0 ? "" : ",") + Literal(st, i);
      }
      out += ");\n";
    }
    sqlite3_finalize(st);
  }
  return out + "COMMIT;\n";
}

/* The committed corpus, made into the tenant's file in @p d. */
void LoadCorpus(const Dir & d) {
  std::string sql = ReadAll(Corpus("schema_1.sql"));
  ASSERT_FALSE(sql.empty()) << "no corpus at " << Corpus("schema_1.sql");
  Db db(d.File());
  char * err = nullptr;
  ASSERT_EQ(SQLITE_OK, sqlite3_exec(db.db, sql.c_str(), nullptr, nullptr, &err))
      << (err != nullptr ? err : "");
  sqlite3_free(err);
}

/* How many rows each table of the file holds. */
std::map<std::string, long> RowCounts(const std::string & path) {
  Db d(path);
  std::map<std::string, long> out;
  for (const std::string & t : d.Column("SELECT name FROM sqlite_schema WHERE "
                                        "type = 'table' AND name NOT LIKE "
                                        "'sqlite\\_%' ESCAPE '\\'")) {
    std::vector<std::string> n = d.Column("SELECT count(*) FROM " + Quote(t));
    out[t] = n.empty() ? -1 : std::atol(n[0].c_str());
  }
  return out;
}

std::set<std::string> Lines(const std::string & text, bool skip_types) {
  std::set<std::string> out;
  std::istringstream in(text);
  std::string line;
  while (std::getline(in, line)) {
    if (!(skip_types && !line.empty() && line[0] == 'T')) {
      out.insert(line);
    }
  }
  return out;
}

using snapshot_fixture::Spec;

/* The steps a later layout takes on a store that holds data: a field added
 * to each type (one personal, so a subject column and its index), a column
 * added to a nested group, a new type with a personal field (its tables and
 * blind table), and a save of it. The indexes they record are built after
 * the declaring write commits. */
GDEFSTOR_Result TakeSteps(GDEFSTOR_Store * s) {
  GDEFSTOR_Result rc = snapshot_fixture::InWrite(s, kTenant,
      [](GDEFSTOR_Write * w) {
    std::vector<GDEFSTOR_FieldSpec> line = {
        Spec("sku", GDEFSTOR_FIELD_TEXT, GDEFSTOR_FIELD_INDEXED),
        Spec("qty", GDEFSTOR_FIELD_INTEGER),
        Spec("price", GDEFSTOR_FIELD_DECIMAL, 0, 2),
        Spec("discount", GDEFSTOR_FIELD_DECIMAL, 0, 2),
    };
    std::vector<GDEFSTOR_FieldSpec> root = {
        Spec("number", GDEFSTOR_FIELD_TEXT,
            GDEFSTOR_FIELD_INDEXED | GDEFSTOR_FIELD_TRANSLATABLE),
        Spec("total", GDEFSTOR_FIELD_DECIMAL, 0, 2),
        Spec("placed", GDEFSTOR_FIELD_DATE),
        Spec("paid", GDEFSTOR_FIELD_BOOLEAN),
        Spec("weight", GDEFSTOR_FIELD_FLOAT),
        Spec("note", GDEFSTOR_FIELD_TEXT,
            GDEFSTOR_FIELD_PERSONAL | GDEFSTOR_FIELD_TRANSLATABLE),
        Spec("tags", GDEFSTOR_FIELD_TEXT,
            GDEFSTOR_FIELD_MULTIPLE | GDEFSTOR_FIELD_PER_LANGUAGE),
        Spec("lines", GDEFSTOR_FIELD_GROUP,
            GDEFSTOR_FIELD_MULTIPLE | GDEFSTOR_FIELD_PER_LANGUAGE),
        Spec("memo", GDEFSTOR_FIELD_TEXT, GDEFSTOR_FIELD_PERSONAL),
    };
    root[7].children = line.data();
    root[7].child_count = line.size();
    GDEFSTOR_TypeSpec t;
    std::memset(&t, 0, sizeof t);
    t.size = sizeof t;
    t.name = "shop.order";
    t.name_len = 10;
    t.fields = root.data();
    t.field_count = root.size();
    GDEFSTOR_Result r = gdefstor_type_declare(w, &t);
    std::vector<GDEFSTOR_FieldSpec> cust = {
        Spec("name", GDEFSTOR_FIELD_TEXT, GDEFSTOR_FIELD_INDEXED),
        Spec("born", GDEFSTOR_FIELD_DATETIME),
        Spec("nick", GDEFSTOR_FIELD_TEXT, GDEFSTOR_FIELD_INDEXED),
    };
    t.name = "shop.cust";
    t.name_len = 9;
    t.fields = cust.data();
    t.field_count = cust.size();
    if (r == GDEFSTOR_OK) {
      r = gdefstor_type_declare(w, &t);
    }
    std::vector<GDEFSTOR_FieldSpec> note = {
        Spec("body", GDEFSTOR_FIELD_TEXT, GDEFSTOR_FIELD_INDEXED),
        Spec("owner", GDEFSTOR_FIELD_TEXT, GDEFSTOR_FIELD_PERSONAL),
    };
    t.name = "shop.note";
    t.name_len = 9;
    t.fields = note.data();
    t.field_count = note.size();
    if (r == GDEFSTOR_OK) {
      r = gdefstor_type_declare(w, &t);
    }
    return r;
  });
  if (rc != GDEFSTOR_OK) {
    return rc;
  }
  return snapshot_fixture::InWrite(s, kTenant, [&](GDEFSTOR_Write * w) {
    GDEFSTOR_Type * type = nullptr;
    GDEFSTOR_Tree * tree = nullptr;
    GDEFSTOR_Result r = gdefstor_entity_create(w, "shop.note", 9, "n1", 2, "u9",
        2, 90000, nullptr);
    if (r == GDEFSTOR_OK) {
      r = gdefstor_type_get(s, kTenant, 2, "shop.note", 9, &type);
    }
    if (r == GDEFSTOR_OK) {
      const char json[] =
          "{\"format\":\"defiant-tree/1\",\"root\":{\"body\":\"after\"}}";
      r = gdefstor_tree_from_json(type, (const uint8_t *)json,
          sizeof json - 1, nullptr, &tree);
    }
    if (r == GDEFSTOR_OK) {
      GDEFSTOR_RevisionMeta m = snapshot_fixture::Meta("u9", 90001, "a step");
      r = gdefstor_entity_save(w, "n1", 2, 0, &m, "en", 2, tree, nullptr);
    }
    gdefstor_tree_free(tree);
    gdefstor_type_free(type);
    return r;
  });
}

/* A store made now records version 1, and the whole of version 1 is there
 * from its first write: the ten tenant tables, the four system tables'
 * records and the two tenant indexes. */
TEST(Migration, ANewStoreRecordsSchemaVersionOne) {
  Dir d;
  ASSERT_FALSE(d.path.empty());
  GDEFSTOR_Store * store = Open(d.path);
  ASSERT_NE(nullptr, store);
  ASSERT_EQ(GDEFSTOR_OK, snapshot_fixture::InWrite(store, kTenant,
      [](GDEFSTOR_Write * w) {
    return gdefstor_record_put(w, "core.m", 6, "k", 1, "test/1", 6, (const uint8_t *)"v", 1);
  }));
  gdefstor_store_destroy(store);
  Db db(d.File());
  EXPECT_EQ(std::vector<std::string>({"1"}),
      db.Column("SELECT version FROM dss_schema"));
  EXPECT_EQ(std::vector<std::string>({"dss_copy", "dss_copylang",
                "dss_copywant", "dss_outbox", "dss_outbox_id", "dss_record",
                "dss_seq"}),
      db.Column("SELECT name FROM dss_name WHERE role = 16 ORDER BY name"));
  EXPECT_EQ(std::vector<std::string>({"dss_entity_rid", "dss_type_tno"}),
      db.Column("SELECT name FROM sqlite_schema WHERE type = 'index' AND "
                "name LIKE 'dss\\_%' ESCAPE '\\' ORDER BY name"));
}

/* The committed version-1 store opens as it is and holds its truth, and its
 * current tables, exactly. */
TEST(Migration, TheVersionOneCorpusReadsBackEveryRow) {
  Dir d;
  ASSERT_FALSE(d.path.empty());
  LoadCorpus(d);
  {
    Db db(d.File());
    EXPECT_EQ(std::vector<std::string>({"1"}),
        db.Column("SELECT version FROM dss_schema"));
  }
  GDEFSTOR_Store * store = Open(d.path);
  ASSERT_NE(nullptr, store);
  std::string truth = ReadAll(Corpus("schema_1.truth"));
  ASSERT_FALSE(truth.empty());
  EXPECT_EQ(truth, snapshot_fixture::Dump(store, kTenant, GDEFSTOR_MODEL_TRUTH));
  EXPECT_EQ(ReadAll(Corpus("schema_1.current")),
      snapshot_fixture::Dump(store, kTenant, GDEFSTOR_MODEL_CURRENT));
  gdefstor_store_destroy(store);
}

/* Steps taken on the committed store lose no row: every table holds at least
 * the rows it held, and every truth line but the declarations the steps
 * changed is still there. */
TEST(Migration, EveryStepOnTheVersionOneCorpusKeepsEveryRow) {
  Dir d;
  ASSERT_FALSE(d.path.empty());
  LoadCorpus(d);
  std::map<std::string, long> before = RowCounts(d.File());
  ASSERT_GT(before.size(), 20u);
  std::string truth = ReadAll(Corpus("schema_1.truth"));
  ASSERT_FALSE(truth.empty());
  GDEFSTOR_Store * store = Open(d.path);
  ASSERT_NE(nullptr, store);
  ASSERT_EQ(GDEFSTOR_OK, TakeSteps(store));
  std::string after = snapshot_fixture::Dump(store, kTenant, GDEFSTOR_MODEL_TRUTH);
  gdefstor_store_destroy(store);
  std::set<std::string> kept = Lines(after, false);
  size_t checked = 0;
  for (const std::string & line : Lines(truth, true)) {
    EXPECT_EQ(1u, kept.count(line)) << "a step lost the row: " << line;
    checked++;
  }
  EXPECT_GT(checked, 50u);
  std::map<std::string, long> now = RowCounts(d.File());
  for (const auto & t : before) {
    ASSERT_EQ(1u, now.count(t.first)) << t.first << " is gone";
    EXPECT_GE(now[t.first], t.second) << t.first << " lost rows";
  }
  EXPECT_GT(now.size(), before.size()) << "no step made a table";
}

/* The corpus, written by this layout. */
int WriteCorpus(const std::string & out) {
  Dir d;
  GDEFSTOR_Store * store = Open(d.path);
  if (store == nullptr ||
      snapshot_fixture::Populate(store, kTenant, true) != GDEFSTOR_OK) {
    std::fprintf(stderr, "could not build the fixture\n");
    gdefstor_store_destroy(store);
    return 1;
  }
  std::string truth = snapshot_fixture::Dump(store, kTenant, GDEFSTOR_MODEL_TRUTH);
  std::string current =
      snapshot_fixture::Dump(store, kTenant, GDEFSTOR_MODEL_CURRENT);
  gdefstor_store_destroy(store);
  {
    /* Everything in the file itself, none in the write-ahead log. */
    Db db(d.File());
    sqlite3_wal_checkpoint_v2(db.db, nullptr, SQLITE_CHECKPOINT_TRUNCATE,
        nullptr, nullptr);
  }
  WriteAll(out + "/schema_1.sql", DumpSql(d.File()));
  WriteAll(out + "/schema_1.truth", truth);
  WriteAll(out + "/schema_1.current", current);
  return 0;
}

}  // namespace

int main(int argc, char ** argv) {
  const char * out = std::getenv("GDEFSSQLITE_WRITE_CORPUS");
  if (out != nullptr && out[0] != '\0') {
    return WriteCorpus(out);
  }
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
