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
 * The port's entity conformance suite (model.inc), the purchase-order fixture
 * included, and its key store suite (keystore.inc), on SQLite files. Each
 * store is a fresh directory, and its backend is tee'd (model_util.h): every
 * query the suite asks is also answered by gdefstor_model_scan() over the
 * same rows, and a difference fails the test that asked it.
 */

#include <gtest/gtest.h>

#include <ghoti.io/cutil/allocator.h>
#include <ghoti.io/defiant-storage/defiant-storage.h>
#include <ghoti.io/defiant-storage-sqlite/defiant-storage-sqlite.h>

#include "model_util.h"
#include "tmpdir.h"

#include <filesystem>
#include <map>
#include <mutex>
#include <string>

namespace {

struct Opened {
  std::string dir;
  tee::Tee * tee = nullptr;
};

/* The allocation-failure sweeps open and close stores from several threads at
 * once (model.inc), so the table of open stores is locked. */
std::map<GDEFSTOR_Store *, Opened> & Stores() {
  static std::map<GDEFSTOR_Store *, Opened> m;
  return m;
}

std::mutex & StoresLock() {
  static std::mutex m;
  return m;
}

/* Key stores are closed by the suite itself, so their directories go at exit. */
std::vector<std::string> & KeyDirs() {
  static std::vector<std::string> v;
  return v;
}

GDEFSTOR_Result ToPort(GDEFSSQLITE_Result rc) {
  switch (rc) {
  case GDEFSSQLITE_OK:
    return GDEFSTOR_OK;
  case GDEFSSQLITE_ERR_OOM:
    return GDEFSTOR_ERR_OOM;
  case GDEFSSQLITE_ERR_INVALID:
    return GDEFSTOR_ERR_INVALID;
  default:
    return GDEFSTOR_ERR_INTERNAL;
  }
}

/* Quiet refusals: the suite opens nothing that is refused. */
void Refused(void * ctx, int result, const char * text, size_t len) {
  (void)ctx;
  ADD_FAILURE() << "a file was refused (" << result << "): "
                << std::string(text, len);
}

}  // namespace

void (*ModelBackendHook)(GDEFSTOR_ModelBackend *) = nullptr;

extern "C" GDEFSTOR_Result ModelOpen(GDEFSTOR_Store ** out,
    const GDEFSTOR_Allocator * alloc) {
  Opened o;
  o.dir = MakeTempDir("gdefssqlite-model-");
  if (o.dir.empty()) {
    return GDEFSTOR_ERR_IO;
  }
  GDEFSSQLITE_ModelOptions opts;
  gdefssqlite_model_options_default(&opts);
  opts.on_refusal = Refused;
  /* The conformance suite's subject is the port, not durability; the files
   * and crash tests (test_files.cpp) open at the default. Its allocation-
   * failure tests open a fresh store for every allocation: at FULL the first
   * took 1,149 s on disk and 35 s on tmpfs (2026-10-19). */
  opts.synchronous = GDEFSSQLITE_SYNC_OFF;
  GDEFSTOR_ModelBackend model;
  GDEFSSQLITE_Result rc = gdefssqlite_model_backend(o.dir.c_str(), &opts,
      alloc, &model);
  if (rc != GDEFSSQLITE_OK) {
    std::error_code ec;
    std::filesystem::remove_all(o.dir, ec);
    return ToPort(rc);
  }
  o.tee = new tee::Tee();
  o.tee->on_disagree = [](const std::string & what) {
    ADD_FAILURE() << "the compiled query and the reference scan disagree:\n"
                  << what;
  };
  GDEFSTOR_ModelBackend teed = tee::TeeOf(o.tee, model);
  if (ModelBackendHook != nullptr) {
    ModelBackendHook(&teed);
  }
  GDEFSTOR_Result port = gdefstor_store_open(&teed, alloc, nullptr, out);
  if (port != GDEFSTOR_OK) {
    model.destroy(model.ctx);
    delete o.tee;
    std::error_code ec;
    std::filesystem::remove_all(o.dir, ec);
    return port;
  }
  {
    std::lock_guard<std::mutex> hold(StoresLock());
    Stores()[*out] = o;
  }
  return GDEFSTOR_OK;
}

extern "C" void ModelClose(GDEFSTOR_Store * store) {
  Opened o;
  bool known = false;
  {
    std::lock_guard<std::mutex> hold(StoresLock());
    auto it = Stores().find(store);
    if (it != Stores().end()) {
      o = it->second;
      known = true;
      Stores().erase(it);
    }
  }
  gdefstor_store_destroy(store);
  if (!known) {
    return;
  }
  EXPECT_EQ(0, o.tee->disagreements) << o.tee->first_disagreement;
  delete o.tee;
  std::error_code ec;
  std::filesystem::remove_all(o.dir, ec);
}

GDEFSTOR_Result KeyStoreOpen(const GDEFSTOR_KeyCipher * cipher,
    GDEFSTOR_KeyStore ** out) {
  std::string dir = MakeTempDir("gdefssqlite-keys-");
  if (dir.empty()) {
    return GDEFSTOR_ERR_IO;
  }
  KeyDirs().push_back(dir);
  return ToPort(gdefssqlite_keystore_create(dir.c_str(), cipher, nullptr,
      nullptr, out));
}

#include "model.inc"
namespace model_conformance {
/* The widest trees of the sweep pass the statement bound. */
const int kNestedSweepLimited = 24;
#include "nested.inc"
#include "membership.inc"

namespace nested {

/* SQLite bounds the depth of one expression, which no other engine of this
 * port does, so the deepest query the port and the compiler accept is prepared
 * and run: lists four deep, eight single hops under them, a predicate at the
 * port's depth, sixteen membership rules of which one holds at every node, and
 * a node of eight target types. */
TEST_F(ModelNested, TheDeepestAcceptedQueryRunsOnSqlite) {
  std::vector<std::string> types;
  for (int i = 0; i < GDEFSTOR_NESTED_MAX_TARGETS; i++) {
    types.push_back("nq.h" + std::to_string(i));
    ASSERT_EQ(GDEFSTOR_OK, Declare(types[i].c_str(),
        {F("title", GDEFSTOR_FIELD_TEXT),
            F("next", GDEFSTOR_FIELD_REFERENCE)}));
  }
  Row(kMember, "m1", Text("pr1"), "t");
  std::vector<std::string> ids;
  for (int i = 0; i < GDEFSTOR_NESTED_MAX_TARGETS; i++) {
    ids.push_back("r" + std::to_string(i));
  }
  for (int i = 0; i < GDEFSTOR_NESTED_MAX_TARGETS; i++) {
    Node n;
    n.Set("title", Text("t"))
        .Set("next",
            Ref(ids[(i + 1) % GDEFSTOR_NESTED_MAX_TARGETS].c_str()));
    Make(types[i].c_str(), ids[i], n);
  }

  Tree t;
  std::vector<std::string> principals;
  for (int i = 0; i < 16; i++) {
    principals.push_back("pr" + std::to_string(16 - i));
  }
  std::vector<const GDEFSTOR_QueryNode *> grants;
  for (const std::string & p : principals) {
    grants.push_back(t.q.Op(GDEFSTOR_QUERY_EXISTS,
        {t.q.Op(GDEFSTOR_QUERY_AND,
            {t.Eq(t.q.Field("c0"), p.c_str()),
                t.q.Cmp(GDEFSTOR_QUERY_EQ, t.q.Field("c1"),
                    t.q.Field("title", true))})},
        kMember));
  }
  const GDEFSTOR_QueryNode * any = t.q.Op(GDEFSTOR_QUERY_OR, grants);
  /* The list of rules is four deep: OR, EXISTS, AND and a comparison. */
  const GDEFSTOR_QueryNode * deep = any;
  for (int i = 4; i < GDEFSTOR_QUERY_MAX_DEPTH; i++) {
    deep = t.q.Op(i % 2 == 0 ? GDEFSTOR_QUERY_AND : GDEFSTOR_QUERY_OR,
        {t.Eq(t.q.Field("title"), i % 2 == 0 ? "t" : "no"), deep});
  }
  auto all = [&](const GDEFSTOR_QueryNode * where) {
    std::vector<GDEFSTOR_NestedTarget> out;
    for (const std::string & type : types) {
      out.push_back(t.T(type, where));
    }
    return out;
  };
  size_t at = t.Base(types[0], deep);
  for (int i = 0; i < GDEFSTOR_NESTED_MAX_DEPTH; i++) {
    at = t.Reverse(at, "next", {t.T(types[(7 - i) % 8], any)});
    t.Col(t.F(at, "title"));
  }
  for (int i = 0; i < 7; i++) {
    at = t.Follow(at, "next", {t.T(types[(5 + i) % 8], any)});
  }
  at = t.Follow(at, "next", all(any));
  t.Col(t.F(at, "title"));
  Out out = Fetch(store, t);
  ASSERT_EQ(GDEFSTOR_OK, out.rc);
  EXPECT_FALSE(out.rows.empty());
  ASSERT_EQ(GDEFSTOR_OK, InWrite([&](GDEFSTOR_Write * w) {
    return CheckNested(w, t);
  }));
  /* The predicate is as deep as the port takes: one more is over. */
  t.Targets(0, {t.T(types[0], t.q.Op(GDEFSTOR_QUERY_NOT, {deep}))});
  EXPECT_EQ(GDEFSTOR_ERR_LIMIT, Fetch(store, t).rc);
}

} // namespace nested
} // namespace model_conformance
#include "keystore.inc"

int main(int argc, char ** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  int rc = RUN_ALL_TESTS();
  for (const std::string & d : KeyDirs()) {
    std::error_code ec;
    std::filesystem::remove_all(d, ec);
  }
  return rc;
}
