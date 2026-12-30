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
 * The agreement sweep on SQLite: seeded random data written alike to a
 * SQLite store and to a memory store, and seeded random queries asked of
 * both. Every SQLite answer is also answered by gdefstor_model_scan() over the
 * same SQLite rows (the tee), and must equal the memory backend's answer, page
 * order and total included. The sweep requires that it met the cases that
 * tell engines apart. Seeded sequences of record, counter and outbox calls
 * (story S6a) are made alike on both, and every answer must match. A
 * tenant's snapshot (story S6a3) travels from memory to SQLite and back,
 * every truth row unchanged at each step.
 */

#include <gtest/gtest.h>

#include <ghoti.io/defiant-storage-memory/defiant-storage-memory.h>
#include <ghoti.io/defiant-storage-sqlite/defiant-storage-sqlite.h>
#include <ghoti.io/defiant-storage/nested_query.h>

#include "query_gen.h"
#include "snapshot_fixture.inc"
#include "tmpdir.h"

#include <sqlite3.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>
#include <filesystem>
#include <functional>
#include <random>
#include <regex>
#include <string>
#include <vector>

using namespace tu;

namespace {

struct Seen {
  int queries = 0;
  int nonempty = 0;
  int empty = 0;
  int paged = 0;
  int clamped = 0;
  int partial = 0;
  int sorted = 0;
  int descending = 0;
  int exists = 0;
  int nots = 0;
  int field_field = 0;
  int outer = 0;
  int other_language = 0; /* asked for another language first, with rows */
  int no_tree = 0;        /* asked for "de" first, which no tree is in */
};

struct Sqlite {
  std::string dir = MakeTempDir("gdefssqlite-agree-");
  tee::Tee tee;
  GDEFSTOR_Store * store = nullptr;
  ~Sqlite() {
    gdefstor_store_destroy(store);
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }
};

void OpenSqlite(Sqlite & s, uint32_t seed) {
  ASSERT_FALSE(s.dir.empty());
  GDEFSTOR_ModelBackend model;
  ASSERT_EQ(GDEFSSQLITE_OK, gdefssqlite_model_backend(s.dir.c_str(), nullptr,
      nullptr, &model));
  s.tee.on_disagree = [seed](const std::string & what) {
    ADD_FAILURE() << "seed " << seed << ": the compiled query and the "
                  << "reference scan disagree:\n" << what;
  };
  GDEFSTOR_ModelBackend teed = tee::TeeOf(&s.tee, model);
  ASSERT_EQ(GDEFSTOR_OK, gdefstor_store_open(&teed, nullptr, nullptr,
      &s.store));
}

void Sweep(uint32_t seed, Seen & seen) {
  Sqlite sq;
  OpenSqlite(sq, seed);
  ASSERT_NE(nullptr, sq.store);
  GDEFSTOR_Store * mem = nullptr;
  ASSERT_EQ(GDEFSMEMORY_OK, gdefsmemory_store_create(nullptr, nullptr, &mem));
  /* Two generators with one seed write the same data to each store. */
  qgen::Gen g(seed);
  qgen::Gen gm(seed);
  g.norders = 10 + g.Pick(20);
  gm.norders = 10 + gm.Pick(20);
  ASSERT_EQ(GDEFSTOR_OK, g.Populate(sq.store)) << "seed " << seed;
  ASSERT_EQ(GDEFSTOR_OK, gm.Populate(mem)) << "seed " << seed;
  for (int n = 0; n < 150; n++) {
    qgen::Gen::Built b;
    const char * type = g.Chance(5) ? "shop.cust" : "shop.order";
    g.Make(b, type);
    std::vector<std::string> ids;
    std::vector<std::string> mids;
    uint64_t total = 0;
    uint64_t mtotal = 0;
    GDEFSTOR_Result rc = Ask(sq.store, type, b.q, &ids, &total);
    ASSERT_EQ(GDEFSTOR_OK, rc) << "seed " << seed << " query " << n << ": "
                               << gdefstor_result_string(rc);
    ASSERT_EQ(GDEFSTOR_OK, Ask(mem, type, b.q, &mids, &mtotal));
    EXPECT_EQ(mids, ids) << "seed " << seed << " query " << n
                         << ": SQLite and memory pages differ";
    EXPECT_EQ(mtotal, total) << "seed " << seed << " query " << n;
    uint64_t count = 0;
    ASSERT_EQ(GDEFSTOR_OK, gdefstor_entity_count(sq.store, kTenant, 2, type,
        std::strlen(type), b.q.languages, b.q.language_count, b.q.where,
        &count));
    EXPECT_EQ(total, count) << "seed " << seed << " query " << n;
    seen.queries++;
    (ids.empty() ? seen.empty : seen.nonempty)++;
    seen.paged += b.q.offset > 0 && total > b.q.offset;
    seen.clamped += b.q.limit > GDEFSTOR_QUERY_LIMIT_MAX && total > 0;
    seen.partial += ids.size() < total && !ids.empty();
    seen.sorted += b.q.sort_count > 0 && ids.size() > 2;
    for (size_t k = 0; k < b.q.sort_count; k++) {
      seen.descending += b.q.sorts[k].descending && ids.size() > 2;
    }
    seen.exists += b.exists;
    seen.nots += b.nots;
    seen.field_field += b.field_field;
    seen.outer += b.outer;
    const char first = b.q.language_count > 0 ? b.q.languages[0].tag[0] : ' ';
    seen.other_language += !ids.empty() && first == 'f';
    seen.no_tree += first == 'd';
  }
  EXPECT_EQ(0, sq.tee.disagreements) << sq.tee.first_disagreement;
  EXPECT_EQ(0, sq.tee.refusals);
  EXPECT_EQ(300, sq.tee.queries);
  gdefstor_store_destroy(mem);
}

TEST(Agreement, SqliteMatchesTheReferenceScanAndTheMemoryBackend) {
  Seen s;
  for (uint32_t seed = 1; seed <= 6; seed++) {
    Sweep(seed, s);
  }
  EXPECT_GT(s.nonempty, 300);
  EXPECT_GT(s.empty, 50);
  EXPECT_GT(s.paged, 50);
  EXPECT_GT(s.clamped, 20);
  EXPECT_GT(s.partial, 100);
  EXPECT_GT(s.sorted, 200);
  EXPECT_GT(s.descending, 100);
  EXPECT_GT(s.exists, 50);
  EXPECT_GT(s.nots, 100);
  EXPECT_GT(s.field_field, 20);
  EXPECT_GT(s.outer, 30);
  EXPECT_GT(s.other_language, 50);
  EXPECT_GT(s.no_tree, 50);
}

/* The derived tables, wiped by hand and rebuilt by the port, hold what they
 * held, and the rebuilt store answers as the memory backend does. */
TEST(Agreement, RebuiltCurrentTablesAnswerAlike) {
  Sqlite sq;
  OpenSqlite(sq, 77);
  ASSERT_NE(nullptr, sq.store);
  qgen::Gen g(77);
  ASSERT_EQ(GDEFSTOR_OK, g.Populate(sq.store));
  uint8_t * before = nullptr;
  size_t blen = 0;
  ASSERT_EQ(GDEFSTOR_OK, gdefstor_model_dump(sq.store, kTenant, 2,
      GDEFSTOR_MODEL_CURRENT, &before, &blen));
  /* Wipe the derived tables from outside, so the rebuild has to make them. */
  {
    sqlite3 * db = nullptr;
    ASSERT_EQ(SQLITE_OK, sqlite3_open_v2((sq.dir + "/7431.db").c_str(), &db,
        SQLITE_OPEN_READWRITE, nullptr));
    std::vector<std::string> derived;
    sqlite3_stmt * st = nullptr;
    ASSERT_EQ(SQLITE_OK, sqlite3_prepare_v2(db,
        "SELECT name FROM sqlite_schema WHERE type = 'table' AND (name = "
        "'dss_entity' OR name GLOB 't[0-9]*_n' OR name GLOB 't[0-9]*_c[0-9]*')",
        -1, &st, nullptr));
    while (sqlite3_step(st) == SQLITE_ROW) {
      derived.emplace_back((const char *)sqlite3_column_text(st, 0));
    }
    sqlite3_finalize(st);
    EXPECT_GE(derived.size(), 8u);
    for (const std::string & t : derived) {
      ASSERT_EQ(SQLITE_OK, sqlite3_exec(db, ("DELETE FROM \"" + t + "\"").c_str(),
          nullptr, nullptr, nullptr));
    }
    sqlite3_close_v2(db);
  }
  ASSERT_EQ(GDEFSTOR_OK, InWrite(sq.store, [](GDEFSTOR_Write * w) {
    return gdefstor_model_rebuild(w);
  }));
  uint8_t * after = nullptr;
  size_t alen = 0;
  ASSERT_EQ(GDEFSTOR_OK, gdefstor_model_dump(sq.store, kTenant, 2,
      GDEFSTOR_MODEL_CURRENT, &after, &alen));
  EXPECT_EQ(std::string((char *)before, blen), std::string((char *)after, alen));
  gcu_allocator_free(nullptr, before);
  gcu_allocator_free(nullptr, after);
  for (int n = 0; n < 50; n++) {
    qgen::Gen::Built b;
    g.Make(b, "shop.order");
    std::vector<std::string> ids;
    uint64_t total = 0;
    ASSERT_EQ(GDEFSTOR_OK, Ask(sq.store, "shop.order", b.q, &ids, &total));
  }
  EXPECT_EQ(0, sq.tee.disagreements) << sq.tee.first_disagreement;
}

/* ---- records, counters and the outbox (story S6a) ------------------------ */

/* The record (K), counter (C) and outbox (O) lines of a store's dump. */
std::string SysDump(GDEFSTOR_Store * s) {
  uint8_t * text = nullptr;
  size_t len = 0;
  EXPECT_EQ(GDEFSTOR_OK, gdefstor_model_dump(s, kTenant, 2,
      GDEFSTOR_MODEL_TRUTH, &text, &len));
  std::string all(reinterpret_cast<const char *>(text), len);
  gdefstor_bytes_free(nullptr, text);
  std::string out;
  size_t at = 0;
  while (at < all.size()) {
    size_t nl = all.find('\n', at);
    std::string line = all.substr(at, nl == std::string::npos ? nl : nl - at);
    if (!line.empty() && (line[0] == 'K' || line[0] == 'C' || line[0] == 'O')) {
      out += line + "\n";
    }
    at = nl == std::string::npos ? all.size() : nl + 1;
  }
  return out;
}

/* One call of the sequence, chosen once and made alike on every store. */
struct SysOp {
  int kind = 0;
  /* a write's operations: 0 put, 1 delete, 2 counter, 3 append */
  std::vector<std::pair<int, std::vector<std::string>>> ops;
  bool commit = true;
  std::string a, b;
  int64_t n1 = 0, n2 = 0;
  size_t n3 = 0;
};

/* What @p op did on @p s, as text: the results of its calls in order. */
std::string SysDo(GDEFSTOR_Store * s, const SysOp & op) {
  std::string out;
  auto rc_text = [](GDEFSTOR_Result rc) {
    return std::string(gdefstor_result_string(rc));
  };
  if (op.kind == 0) {
    GDEFSTOR_Write * w = nullptr;
    GDEFSTOR_Result rc = gdefstor_write_begin(s, kTenant, 2, nullptr, &w);
    if (rc != GDEFSTOR_OK) {
      return "begin " + rc_text(rc);
    }
    for (const auto & o : op.ops) {
      const std::vector<std::string> & v = o.second;
      if (o.first == 0) {
        rc = gdefstor_record_put(w, v[0].data(), v[0].size(), v[1].data(),
            v[1].size(), "test/1", 6, reinterpret_cast<const uint8_t *>(v[2].data()),
            v[2].size());
        out += "put " + rc_text(rc) + ";";
      } else if (o.first == 1) {
        int gone = -1;
        rc = gdefstor_record_delete(w, v[0].data(), v[0].size(), v[1].data(),
            v[1].size(), &gone);
        out += "del " + rc_text(rc) + " " + std::to_string(gone) + ";";
      } else if (o.first == 2) {
        uint64_t n = 0;
        rc = gdefstor_counter_next(w, v[0].data(), v[0].size(), &n);
        out += "next " + rc_text(rc) + " " + std::to_string(n) + ";";
      } else {
        uint64_t seq = 0;
        rc = gdefstor_model_outbox_append(w, v[0].data(), v[0].size(),
            v[1].data(), v[1].size(), "e/1", 3,
            reinterpret_cast<const uint8_t *>(v[2].data()), v[2].size(), &seq);
        out += "append " + rc_text(rc) + " " + std::to_string(seq) + ";";
      }
    }
    rc = op.commit ? gdefstor_write_commit(w) : gdefstor_write_abort(w);
    return out + (op.commit ? "commit " : "abort ") + rc_text(rc);
  }
  if (op.kind == 1) {
    int found = 0;
    uint8_t * bytes = nullptr;
    size_t len = 0;
    uint64_t n = 0;
    GDEFSTOR_Result rc = gdefstor_record_get(s, kTenant, 2, op.a.data(),
        op.a.size(), op.b.data(), op.b.size(), &found, &bytes, &len, nullptr, nullptr);
    out = "get " + rc_text(rc) + " " +
          (found ? std::string(reinterpret_cast<const char *>(bytes), len)
                 : std::string("<missing>"));
    gdefstor_bytes_free(nullptr, bytes);
    rc = gdefstor_counter_peek(s, kTenant, 2, "core.epoch", 10, &n);
    return out + " peek " + rc_text(rc) + " " + std::to_string(n);
  }
  if (op.kind == 2) {
    GDEFSTOR_RecordList * l = nullptr;
    GDEFSTOR_Result rc = gdefstor_record_list(s, kTenant, 2, op.a.data(),
        op.a.size(), op.b.data(), op.b.size(), (uint64_t)op.n1, op.n3, &l);
    out = "list " + rc_text(rc);
    for (size_t i = 0; i < gdefstor_record_list_count(l); i++) {
      const char * k = nullptr;
      size_t kn = 0;
      const uint8_t * b = nullptr;
      size_t bn = 0;
      gdefstor_record_list_item(l, i, &k, &kn, &b, &bn, nullptr, nullptr);
      out += " " + std::string(k, kn) + "=" +
             std::string(reinterpret_cast<const char *>(b), bn);
    }
    gdefstor_record_list_free(l);
    return out;
  }
  if (op.kind == 3) {
    GDEFSTOR_OutboxClaim * c = nullptr;
    GDEFSTOR_Result rc = gdefstor_model_outbox_claim(s, kTenant, 2,
        op.a.data(), op.a.size(), op.n1, op.n2, op.n3, &c);
    out = "claim " + rc_text(rc);
    for (size_t i = 0; i < gdefstor_model_outbox_claim_count(c); i++) {
      GDEFSTOR_OutboxEntry e;
      std::memset(&e, 0, sizeof e);
      e.size = sizeof e;
      gdefstor_model_outbox_claim_entry(c, i, &e);
      out += " " + std::string(e.public_id, e.public_id_len) + "@" +
             std::to_string(e.seq) + "/" + std::to_string(e.failures);
    }
    gdefstor_model_outbox_claim_free(c);
    return out;
  }
  if (op.kind == 4) {
    const char * ids[] = {op.a.c_str(), op.b.c_str()};
    size_t lens[] = {op.a.size(), op.b.size()};
    size_t gone = 0;
    GDEFSTOR_Result rc = gdefstor_model_outbox_delivered(s, kTenant, 2, ids,
        lens, 2, &gone);
    return "delivered " + rc_text(rc) + " " + std::to_string(gone);
  }
  int parked = -1;
  uint64_t n = 0;
  GDEFSTOR_Result rc = gdefstor_model_outbox_failed(s, kTenant, 2, op.a.data(),
      op.a.size(), op.n1, &parked);
  out = "failed " + rc_text(rc) + " " + std::to_string(parked);
  rc = gdefstor_model_outbox_parked(s, kTenant, 2, "", 0, &n);
  return out + " parked " + rc_text(rc) + " " + std::to_string(n);
}

/* ---- copies built while saves and chain changes run ---------------------- */

GDEFSTOR_Result WantCopies(GDEFSTOR_Store * s, bool on) {
  static const GDEFSTOR_QueryLanguage fr[] = {{"fr", 2}};
  static const GDEFSTOR_QueryLanguage ca[] = {{"fr-CA", 5}, {"fr", 2}};
  static const GDEFSTOR_CopyChain chains[] = {{fr, 1}, {ca, 2}};
  GDEFSTOR_Write * w = nullptr;
  GDEFSTOR_Result rc = gdefstor_write_begin(s, kTenant, 2, nullptr, &w);
  if (rc != GDEFSTOR_OK) {
    return rc;
  }
  rc = gdefstor_copies_set(w, chains, on ? 2 : 0);
  if (rc != GDEFSTOR_OK) {
    gdefstor_write_abort(w);
    return rc;
  }
  return gdefstor_write_commit(w);
}

/* One thread of saves, translations of @p a's records with the chains turned
 * off and on between them, against one of build batches on @p b. A call may
 * lose to the other (BUSY or a conflict) and is made again; nothing else may
 * fail. */
void CopiesRace(GDEFSTOR_Store * a, GDEFSTOR_Store * b, qgen::Gen & g,
    int * saves, int * lost_saves, int * batches, int * lost_batches) {
  std::atomic<bool> done{false};
  std::string builder_failed;
  std::thread builder([&] {
    int remaining = 1;
    while (!done.load()) {
      /* A call with nothing to do is not a batch of the race. */
      const bool work = remaining != 0;
      GDEFSTOR_Result rc = gdefstor_copies_build(b, kTenant, 2, 3, &remaining);
      *batches += work || remaining != 0 || rc != GDEFSTOR_OK;
      if (rc == GDEFSTOR_ERR_BUSY || rc == GDEFSTOR_ERR_CONFLICT) {
        *lost_batches += 1;
      } else if (rc != GDEFSTOR_OK) {
        builder_failed = gdefstor_result_string(rc);
        break;
      } else if (remaining == 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
    }
  });
  GDEFSTOR_Result rc = GDEFSTOR_OK;
  for (int i = 0; i < 120 && rc == GDEFSTOR_OK; i++) {
    /* Room for the builder, which an engine's lock would otherwise starve. */
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    const std::string pid = g.OrderId(1 + i % g.norders);
    std::string source = "en";
    GDEFSTOR_Entity * e = nullptr;
    if (gdefstor_entity_get(a, kTenant, 2, pid.data(), pid.size(), &e) ==
        GDEFSTOR_OK) {
      GDEFSTOR_EntityInfo info;
      std::memset(&info, 0, sizeof info);
      info.size = sizeof info;
      gdefstor_entity_info(e, &info);
      if (info.source_language_len > 0) {
        source.assign(info.source_language, info.source_language_len);
      }
      gdefstor_entity_free(e);
    }
    for (int tries = 0; tries < 1000; tries++) {
      rc = i % 17 == 16
               ? WantCopies(a, (i / 17) % 2 == 1)
               : g.TranslateOne(a, pid, true, source, "fr");
      *saves += 1;
      if (rc != GDEFSTOR_ERR_BUSY && rc != GDEFSTOR_ERR_CONFLICT) {
        break;
      }
      *lost_saves += 1;
    }
  }
  done.store(true);
  builder.join();
  EXPECT_EQ(GDEFSTOR_OK, rc) << gdefstor_result_string(rc);
  EXPECT_EQ("", builder_failed);
}

/* Built to the end, the copies answer as the current tables do. */
void CopiesAnswerAlike(GDEFSTOR_Store * s, qgen::Gen & g, uint32_t seed) {
  ASSERT_EQ(GDEFSTOR_OK, WantCopies(s, true));
  for (int remaining = 1, i = 0; remaining != 0; i++) {
    ASSERT_LT(i, 1000);
    ASSERT_EQ(GDEFSTOR_OK,
        gdefstor_copies_build(s, kTenant, 2, 50, &remaining));
  }
  std::vector<std::unique_ptr<qgen::Gen::Built>> asked;
  std::vector<std::vector<std::string>> with;
  std::vector<uint64_t> totals;
  for (int n = 0; n < 150; n++) {
    asked.push_back(std::make_unique<qgen::Gen::Built>());
    g.Make(*asked.back(), "shop.order");
    with.emplace_back();
    uint64_t total = 0;
    ASSERT_EQ(GDEFSTOR_OK,
        Ask(s, "shop.order", asked.back()->q, &with.back(), &total));
    totals.push_back(total);
  }
  ASSERT_EQ(GDEFSTOR_OK, WantCopies(s, false));
  for (int n = 0; n < 150; n++) {
    std::vector<std::string> ids;
    uint64_t total = 0;
    ASSERT_EQ(GDEFSTOR_OK,
        Ask(s, "shop.order", asked[n]->q, &ids, &total));
    EXPECT_EQ(ids, with[n]) << "seed " << seed << " query " << n;
    EXPECT_EQ(total, totals[n]) << "seed " << seed << " query " << n;
  }
}

TEST(Agreement, CopiesBuiltWhileSavesRunAnswerAlike) {
  Sqlite dir;
  ASSERT_FALSE(dir.dir.empty());
  GDEFSSQLITE_ModelOptions o;
  gdefssqlite_model_options_default(&o);
  o.busy_timeout_ms = 60000;
  o.synchronous = GDEFSSQLITE_SYNC_OFF;
  GDEFSTOR_Store * other = nullptr;
  for (GDEFSTOR_Store ** s : {&dir.store, &other}) {
    ASSERT_EQ(GDEFSSQLITE_OK, gdefssqlite_model_store_create(dir.dir.c_str(),
        &o, nullptr, nullptr, s));
  }
  qgen::Gen g(23);
  g.norders = 30;
  ASSERT_EQ(GDEFSTOR_OK, g.Populate(dir.store));
  ASSERT_EQ(GDEFSTOR_OK, WantCopies(dir.store, true));
  int saves = 0, lost_saves = 0, batches = 0, lost_batches = 0;
  CopiesRace(dir.store, other, g, &saves, &lost_saves, &batches,
      &lost_batches);
  std::printf("copies race, SQLite: %d saves, %d lost; %d batches, %d lost\n",
      saves, lost_saves, batches, lost_batches);
  EXPECT_LT(0, batches);
  CopiesAnswerAlike(dir.store, g, 23);
  gdefstor_store_destroy(other);
}

struct Statements {
  bool on = false;
  std::vector<std::string> sql;
};

void CopyStatement(void * ctx, const GDEFSSQLITE_StatementStats * st) {
  auto * seen = static_cast<Statements *>(ctx);
  std::string sql(st->sql, st->sql_len);
  if (seen->on && !st->exec && sql.find("_l0\"") != std::string::npos) {
    seen->sql.push_back(sql);
  }
}

/* The plan lines of @p sql against the tenant's file. */
std::vector<std::string> PlanOf(const std::string & file,
    const std::string & sql) {
  std::vector<std::string> out;
  sqlite3 * db = nullptr;
  sqlite3_stmt * st = nullptr;
  EXPECT_EQ(SQLITE_OK, sqlite3_open_v2(file.c_str(), &db, SQLITE_OPEN_READONLY,
      nullptr));
  EXPECT_EQ(SQLITE_OK, sqlite3_prepare_v2(db,
      ("EXPLAIN QUERY PLAN " + sql).c_str(), -1, &st, nullptr))
      << sqlite3_errmsg(db);
  while (st != nullptr && sqlite3_step(st) == SQLITE_ROW) {
    out.push_back(reinterpret_cast<const char *>(sqlite3_column_text(st, 3)));
  }
  sqlite3_finalize(st);
  sqlite3_close_v2(db);
  return out;
}

/* A filter seeks the copy's index by value; a sort with a total reads each
 * record's copy by its key, and one without reads the index in its order. */
TEST(Agreement, CopyPlansSeekByValueAndByRecord) {
  Sqlite sq;
  ASSERT_FALSE(sq.dir.empty());
  Statements seen;
  GDEFSSQLITE_ModelOptions o;
  gdefssqlite_model_options_default(&o);
  o.on_statement = CopyStatement;
  o.on_statement_ctx = &seen;
  ASSERT_EQ(GDEFSSQLITE_OK, gdefssqlite_model_store_create(sq.dir.c_str(), &o,
      nullptr, nullptr, &sq.store));
  qgen::Gen g(11);
  g.norders = 40;
  ASSERT_EQ(GDEFSTOR_OK, g.Populate(sq.store));
  const GDEFSTOR_QueryLanguage fr = {"fr", 2};
  const GDEFSTOR_CopyChain chain = {&fr, 1};
  GDEFSTOR_Write * w = nullptr;
  ASSERT_EQ(GDEFSTOR_OK,
      gdefstor_write_begin(sq.store, kTenant, 2, nullptr, &w));
  ASSERT_EQ(GDEFSTOR_OK, gdefstor_copies_set(w, &chain, 1));
  ASSERT_EQ(GDEFSTOR_OK, gdefstor_write_commit(w));
  for (int remaining = 1, i = 0; remaining != 0; i++) {
    ASSERT_LT(i, 100);
    ASSERT_EQ(GDEFSTOR_OK,
        gdefstor_copies_build(sq.store, kTenant, 2, 50, &remaining));
  }

  GDEFSTOR_NestedTarget target = {};
  target.size = sizeof target;
  target.type = "shop.order";
  target.type_len = 10;
  GDEFSTOR_NestedSort sort = {};
  sort.size = sizeof sort;
  sort.key.kind = GDEFSTOR_QUERY_FIELD;
  sort.key.field = "number";
  sort.key.field_len = 6;
  GDEFSTOR_NestedNode node = {};
  node.size = sizeof node;
  node.kind = GDEFSTOR_NESTED_BASE;
  node.targets = &target;
  node.target_count = 1;
  node.sorts = &sort;
  node.sort_count = 1;
  GDEFSTOR_NestedQuery q = {};
  q.size = sizeof q;
  q.nodes = &node;
  q.node_count = 1;
  q.languages = &fr;
  q.language_count = 1;
  q.limit = 5;
  const std::string file = sq.dir + "/7431.db";
  for (int skip_total = 0; skip_total < 2; skip_total++) {
    q.skip_total = skip_total;
    seen.sql.clear();
    seen.on = true;
    GDEFSTOR_NestedResult * r = nullptr;
    ASSERT_EQ(GDEFSTOR_OK,
        gdefstor_nested_query(sq.store, kTenant, 2, &q, &r));
    gdefstor_nested_result_free(r);
    seen.on = false;
    ASSERT_FALSE(seen.sql.empty());
    std::string plan;
    for (const std::string & sql : seen.sql) {
      for (const std::string & line : PlanOf(file, sql)) {
        plan += line + "\n";
      }
    }
    if (skip_total == 0) {
      EXPECT_NE(std::string::npos, plan.find("cno=? AND ent=? AND item=?"))
          << plan;
    } else {
      EXPECT_NE(std::string::npos, plan.find("_k0_")) << plan;
      EXPECT_EQ(std::string::npos, plan.find("SCAN a1")) << plan;
    }
  }

  /* A `require` on the copied field seeks the copy's index by value, with a
   * total and without one. */
  const std::string wanted = "n1";
  GDEFSTOR_Value value = {};
  value.type = GDEFSTOR_FIELD_TEXT;
  value.bytes = reinterpret_cast<const uint8_t *>(wanted.data());
  value.len = wanted.size();
  GDEFSTOR_QueryNode eq = {};
  eq.op = GDEFSTOR_QUERY_EQ;
  eq.left = sort.key;
  eq.right.kind = GDEFSTOR_QUERY_VALUES;
  eq.right.values = &value;
  eq.right.value_count = 1;
  node.require = &eq;
  for (int skip_total = 0; skip_total < 2; skip_total++) {
    q.skip_total = skip_total;
    seen.sql.clear();
    seen.on = true;
    GDEFSTOR_NestedResult * r = nullptr;
    ASSERT_EQ(GDEFSTOR_OK,
        gdefstor_nested_query(sq.store, kTenant, 2, &q, &r));
    gdefstor_nested_result_free(r);
    seen.on = false;
    ASSERT_FALSE(seen.sql.empty());
    std::string plan;
    for (const std::string & sql : seen.sql) {
      for (const std::string & line : PlanOf(file, sql)) {
        plan += line + "\n";
      }
    }
    EXPECT_TRUE(std::regex_search(plan,
        std::regex("t[0-9]+_k0_[0-9]+ \\(cno=\\? AND v[0-9]+=\\?")))
        << plan;
  }
}

/* A copy row written over from outside changes what a filter and a sort
 * answer, which shows they read it, and no column or test column, which
 * shows nothing else does. */
TEST(Agreement, ACopyIsReadByFiltersAndSortsAlone) {
  Sqlite sq;
  ASSERT_FALSE(sq.dir.empty());
  GDEFSTOR_ModelBackend model;
  ASSERT_EQ(GDEFSSQLITE_OK, gdefssqlite_model_backend(sq.dir.c_str(), nullptr,
      nullptr, &model));
  ASSERT_EQ(GDEFSTOR_OK, gdefstor_store_open(&model, nullptr, nullptr,
      &sq.store));
  qgen::Gen g(11);
  g.norders = 20;
  ASSERT_EQ(GDEFSTOR_OK, g.Populate(sq.store));
  const GDEFSTOR_QueryLanguage fr = {"fr", 2};
  const GDEFSTOR_CopyChain chain = {&fr, 1};
  GDEFSTOR_Write * w = nullptr;
  ASSERT_EQ(GDEFSTOR_OK,
      gdefstor_write_begin(sq.store, kTenant, 2, nullptr, &w));
  ASSERT_EQ(GDEFSTOR_OK, gdefstor_copies_set(w, &chain, 1));
  ASSERT_EQ(GDEFSTOR_OK, gdefstor_write_commit(w));
  for (int remaining = 1, i = 0; remaining != 0; i++) {
    ASSERT_LT(i, 100);
    ASSERT_EQ(GDEFSTOR_OK,
        gdefstor_copies_build(sq.store, kTenant, 2, 50, &remaining));
  }

  GDEFSTOR_QueryOperand number;
  std::memset(&number, 0, sizeof number);
  number.kind = GDEFSTOR_QUERY_FIELD;
  number.field = "number";
  number.field_len = 6;
  const std::string marked = "zzz";
  GDEFSTOR_Value value;
  std::memset(&value, 0, sizeof value);
  value.type = GDEFSTOR_FIELD_TEXT;
  value.bytes = reinterpret_cast<const uint8_t *>(marked.data());
  value.len = marked.size();
  GDEFSTOR_QueryOperand constant;
  std::memset(&constant, 0, sizeof constant);
  constant.kind = GDEFSTOR_QUERY_VALUES;
  constant.values = &value;
  constant.value_count = 1;
  GDEFSTOR_QueryNode eq;
  std::memset(&eq, 0, sizeof eq);
  eq.op = GDEFSTOR_QUERY_EQ;
  eq.left = number;
  eq.right = constant;
  GDEFSTOR_QuerySort sort;
  std::memset(&sort, 0, sizeof sort);
  sort.key = number;
  GDEFSTOR_Query q;
  std::memset(&q, 0, sizeof q);
  q.size = sizeof q;
  q.languages = &fr;
  q.language_count = 1;
  std::vector<std::string> before, after, matched;
  uint64_t total = 0;
  q.sorts = &sort;
  q.sort_count = 1;
  ASSERT_EQ(GDEFSTOR_OK, Ask(sq.store, "shop.order", q, &before, &total));
  q.where = &eq;
  ASSERT_EQ(GDEFSTOR_OK, Ask(sq.store, "shop.order", q, &matched, &total));
  EXPECT_EQ(0u, total);

  /* Give the last record of the sort a value that sorts it first. */
  ASSERT_LT(2u, before.size());
  {
    sqlite3 * db = nullptr;
    ASSERT_EQ(SQLITE_OK, sqlite3_open_v2((sq.dir + "/7431.db").c_str(), &db,
        SQLITE_OPEN_READWRITE, nullptr));
    auto one = [&](const std::string & sql) {
      sqlite3_stmt * st = nullptr;
      std::string out;
      EXPECT_EQ(SQLITE_OK,
          sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr))
          << sql << ": " << sqlite3_errmsg(db);
      if (st != nullptr && sqlite3_step(st) == SQLITE_ROW) {
        out = reinterpret_cast<const char *>(sqlite3_column_text(st, 0));
      }
      sqlite3_finalize(st);
      return out;
    };
    const std::string t = "t" +
        one("SELECT tno FROM dss_type WHERE name = 'shop.order'") + "_l0";
    const std::string col = one("SELECT name FROM pragma_table_info('" + t +
        "') WHERE name GLOB 'v[0-9]*' AND name NOT GLOB '*f' LIMIT 1");
    ASSERT_FALSE(col.empty()) << t;
    ASSERT_EQ(SQLITE_OK, sqlite3_exec(db, ("UPDATE " + t + " SET " + col +
        " = ' ' || 'zzz' WHERE ent = (SELECT rid FROM " +
        t.substr(0, t.size() - 3) + "_e WHERE pid = '" + before.back() + "')")
        .c_str(), nullptr, nullptr, nullptr));
    sqlite3_close(db);
  }
  const std::string shifted = " zzz";
  value.bytes = reinterpret_cast<const uint8_t *>(shifted.data());
  value.len = shifted.size();
  ASSERT_EQ(GDEFSTOR_OK, Ask(sq.store, "shop.order", q, &matched, &total));
  ASSERT_EQ(1u, total);
  EXPECT_EQ(before.back(), matched[0]);
  q.where = nullptr;
  ASSERT_EQ(GDEFSTOR_OK, Ask(sq.store, "shop.order", q, &after, &total));
  EXPECT_NE(before, after);

  /* The nested form: the filter finds it; its column and its test do not. */
  GDEFSTOR_NestedTarget target;
  std::memset(&target, 0, sizeof target);
  target.size = sizeof target;
  target.type = "shop.order";
  target.type_len = 10;
  target.where = &eq;
  GDEFSTOR_NestedNode node;
  std::memset(&node, 0, sizeof node);
  node.size = sizeof node;
  node.kind = GDEFSTOR_NESTED_BASE;
  node.targets = &target;
  node.target_count = 1;
  const GDEFSTOR_QueryNode * tests[1] = {&eq};
  GDEFSTOR_NestedColumn cols[2];
  std::memset(cols, 0, sizeof cols);
  cols[0].size = sizeof cols[0];
  cols[0].operand = number;
  cols[1].size = sizeof cols[1];
  cols[1].tests = tests;
  cols[1].test_count = 1;
  GDEFSTOR_NestedQuery nq;
  std::memset(&nq, 0, sizeof nq);
  nq.size = sizeof nq;
  nq.nodes = &node;
  nq.node_count = 1;
  nq.columns = cols;
  nq.column_count = 2;
  nq.languages = &fr;
  nq.language_count = 1;
  GDEFSTOR_NestedResult * r = nullptr;
  ASSERT_EQ(GDEFSTOR_OK, gdefstor_nested_query(sq.store, kTenant, 2, &nq, &r));
  ASSERT_EQ(1u, gdefstor_nested_result_rows(r));
  GDEFSTOR_NestedValue v;
  std::memset(&v, 0, sizeof v);
  v.size = sizeof v;
  ASSERT_EQ(GDEFSTOR_OK, gdefstor_nested_result_value(r, 0, 0, &v));
  EXPECT_NE(shifted, std::string(
      reinterpret_cast<const char *>(v.value.bytes), v.value.len));
  ASSERT_EQ(GDEFSTOR_OK, gdefstor_nested_result_value(r, 0, 1, &v));
  EXPECT_EQ(0, v.value.integer);
  gdefstor_nested_result_free(r);
}

/* A seeded sequence of record, counter and outbox calls, made alike on every
 * store of @p st: every answer, and at the end every record, counter and
 * outbox row, must be the same on all. */
void SystemAgree(const std::vector<GDEFSTOR_Store *> & st, uint32_t seed,
    int * out_claimed, int * out_aborts) {
  const char * const nss[] = {"core.module", "core.name"};
  const char * const keys[] = {"a", "a.b", "a:c", "b", "B", "b-1"};
  const char * const streams[] = {"core.bus", "core.log"};
  std::mt19937 rng(seed);
  auto pick = [&](size_t n) { return static_cast<size_t>(rng() % n); };
  int64_t clock = 0;
  int pids = 0;
  for (int step = 0; step < 250; step++) {
    SysOp op;
    op.kind = static_cast<int>(pick(6));
    if (op.kind == 0) {
      op.commit = pick(5) != 0;
      int n = 1 + static_cast<int>(pick(3));
      for (int i = 0; i < n; i++) {
        int k = static_cast<int>(pick(4));
        std::vector<std::string> v;
        if (k == 0) {
          v = {nss[pick(2)], keys[pick(6)], "v" + std::to_string(rng() % 100)};
        } else if (k == 1) {
          v = {nss[pick(2)], keys[pick(6)]};
        } else if (k == 2) {
          v = {pick(2) == 0 ? "core.epoch" : "core.next"};
        } else {
          v = {streams[pick(2)], "p" + std::to_string(++pids),
              std::string("{\"n\":") + std::to_string(pids) + "}"};
        }
        op.ops.push_back(std::make_pair(k, v));
      }
      *out_aborts += !op.commit;
    } else if (op.kind == 1) {
      op.a = nss[pick(2)];
      op.b = keys[pick(6)];
    } else if (op.kind == 2) {
      op.a = nss[pick(2)];
      op.b = pick(2) == 0 ? "" : std::string(keys[pick(6)], 1);
      op.n1 = static_cast<int64_t>(pick(3));
      op.n3 = 1 + pick(4);
    } else if (op.kind == 3) {
      clock += static_cast<int64_t>(pick(25));
      op.a = streams[pick(2)];
      op.n1 = 1 + static_cast<int64_t>(pick(30));
      op.n2 = clock;
      op.n3 = 1 + pick(3);
    } else if (op.kind == 4) {
      op.a = "p" + std::to_string(1 + pick(static_cast<size_t>(pids + 1)));
      op.b = "p" + std::to_string(1 + pick(static_cast<size_t>(pids + 1)));
    } else {
      op.a = "p" + std::to_string(1 + pick(static_cast<size_t>(pids + 1)));
      op.n1 = clock;
    }
    std::string first = SysDo(st[0], op);
    *out_claimed += op.kind == 3 && first.find('@') != std::string::npos;
    for (size_t k = 1; k < st.size(); k++) {
      EXPECT_EQ(first, SysDo(st[k], op)) << "seed " << seed << " step " << step
                                         << " store " << k;
    }
    if (::testing::Test::HasFailure()) {
      return;
    }
  }
  std::string dump = SysDump(st[0]);
  EXPECT_FALSE(dump.empty());
  for (size_t k = 1; k < st.size(); k++) {
    EXPECT_EQ(dump, SysDump(st[k])) << "seed " << seed << " store " << k;
  }
}

/* Memory and SQLite give the same answer to every call of seeded sequences of
 * record, counter and outbox calls, and end holding the same rows. */
TEST(Agreement, RecordsCountersAndTheOutboxAgreeWithTheMemoryBackend) {
  int claimed = 0;
  int aborts = 0;
  for (uint32_t seed = 1; seed <= 6 && !HasFailure(); seed++) {
    Sqlite sq;
    OpenSqlite(sq, seed);
    ASSERT_NE(nullptr, sq.store);
    GDEFSTOR_Store * mem = nullptr;
    ASSERT_EQ(GDEFSMEMORY_OK, gdefsmemory_store_create(nullptr, nullptr, &mem));
    SystemAgree({mem, sq.store}, seed, &claimed, &aborts);
    gdefstor_store_destroy(mem);
  }
  EXPECT_GE(claimed, 30);
  EXPECT_GE(aborts, 10);
}

/* One tenant's snapshot from memory into SQLite, from SQLite (reopened from
 * its files) into a second memory store: the truth dump is byte-identical
 * at every step, the current tables are rebuilt alike, and every step
 * exports the same bytes. Once for the fixture of every kind of truth, and
 * once for each of three seeded random populations. */
void TravelsAndComesBack(const std::function<GDEFSTOR_Result(GDEFSTOR_Store *)> &
                             fill,
    const std::string & what) {
  GDEFSTOR_Store * mem = nullptr;
  ASSERT_EQ(GDEFSMEMORY_OK, gdefsmemory_store_create(nullptr, nullptr, &mem));
  ASSERT_EQ(GDEFSTOR_OK, fill(mem)) << what;
  std::string truth = snapshot_fixture::Dump(mem, kTenant, GDEFSTOR_MODEL_TRUTH);
  std::string current =
      snapshot_fixture::Dump(mem, kTenant, GDEFSTOR_MODEL_CURRENT);
  ASSERT_FALSE(truth.empty()) << what;
  std::string zip = snapshot_fixture::Export(mem, kTenant);
  ASSERT_FALSE(zip.empty()) << what;
  gdefstor_store_destroy(mem);
  Sqlite sq;
  OpenSqlite(sq, 0);
  ASSERT_NE(nullptr, sq.store);
  std::string why;
  ASSERT_EQ(GDEFSTOR_OK, snapshot_fixture::Import(sq.store, kTenant, zip, &why))
      << what << ": " << why;
  EXPECT_EQ(truth, snapshot_fixture::Dump(sq.store, kTenant,
                       GDEFSTOR_MODEL_TRUTH))
      << what << ": memory to SQLite";
  EXPECT_EQ(current, snapshot_fixture::Dump(sq.store, kTenant,
                         GDEFSTOR_MODEL_CURRENT))
      << what;
  /* What SQLite holds is in its files, not in the store that wrote it. */
  gdefstor_store_destroy(sq.store);
  sq.store = nullptr;
  OpenSqlite(sq, 0);
  ASSERT_NE(nullptr, sq.store);
  EXPECT_EQ(truth, snapshot_fixture::Dump(sq.store, kTenant,
                       GDEFSTOR_MODEL_TRUTH))
      << what << ": SQLite reopened";
  std::string from_lite = snapshot_fixture::Export(sq.store, kTenant);
  EXPECT_EQ(zip, from_lite) << what;
  GDEFSTOR_Store * back = nullptr;
  ASSERT_EQ(GDEFSMEMORY_OK, gdefsmemory_store_create(nullptr, nullptr, &back));
  ASSERT_EQ(GDEFSTOR_OK,
      snapshot_fixture::Import(back, kTenant, from_lite, &why))
      << what << ": " << why;
  EXPECT_EQ(truth, snapshot_fixture::Dump(back, kTenant, GDEFSTOR_MODEL_TRUTH))
      << what << ": SQLite to memory";
  EXPECT_EQ(current, snapshot_fixture::Dump(back, kTenant,
                         GDEFSTOR_MODEL_CURRENT))
      << what;
  EXPECT_EQ(zip, snapshot_fixture::Export(back, kTenant)) << what;
  gdefstor_store_destroy(back);
}

TEST(Agreement, ASnapshotTravelsFromMemoryToSqliteAndBackUnchanged) {
  TravelsAndComesBack([](GDEFSTOR_Store * s) {
    return snapshot_fixture::Populate(s, kTenant, false);
  }, "the fixture");
  for (uint32_t seed = 1; seed <= 3 && !HasFailure(); seed++) {
    TravelsAndComesBack([seed](GDEFSTOR_Store * s) {
      qgen::Gen g(seed);
      g.norders = 10 + g.Pick(20);
      return g.Populate(s);
    }, "seed " + std::to_string(seed));
  }
}

}  // namespace

int main(int argc, char ** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
