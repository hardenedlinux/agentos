/**
 * Copyright (C) 2026  HardenedLinux community
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

// ADR-019: the Reviewer runs generated code in the Worker sandbox. These
// tests end at the trial run: the code always raises, which rejects it
// before any LLM is called, and reports what it could reach in result.json.

#include "agentos/code_reviewer.h"
#include "agentos/home_init.h"

#include <gtest/gtest.h>
#include <rapidjson/document.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>

namespace fs = std::filesystem;

class CodeReviewerSandboxTest : public ::testing::Test
{
protected:
  fs::path home_;
  fs::path outside_;

  void SetUp () override
  {
    char tmpl[] = "/tmp/agentos_review_XXXXXX";
    home_ = ::mkdtemp (tmpl);
    char tmpl2[] = "/tmp/agentos_outside_XXXXXX";
    outside_ = ::mkdtemp (tmpl2);
    std::ofstream (outside_ / "secret") << "secret";
    ::setenv ("AGENTOS_HOME", home_.c_str (), 1);
    ::setenv ("AGENTOS_ADVISER_API_KEY", "leaked-key", 1);
    agentos::initialise_home (home_);
  }
  void TearDown () override
  {
    ::unsetenv ("AGENTOS_HOME");
    ::unsetenv ("AGENTOS_ADVISER_API_KEY");
    std::error_code ec;
    fs::remove_all (home_, ec);
    fs::remove_all (outside_, ec);
  }

  // Runs `impl` through the Reviewer and returns the rejection reason.
  std::string trial (const std::string &impl)
  {
    rapidjson::StringBuffer buf;
    rapidjson::Writer<rapidjson::StringBuffer> w (buf);
    w.StartObject ();
    w.Key ("task_id");
    w.String ("t");
    w.Key ("forge_job_id");
    w.String ("f");
    w.Key ("requirement");
    w.StartObject ();
    w.EndObject ();
    w.Key ("writer_output");
    w.StartObject ();
    w.Key ("impl_code");
    w.String (impl.c_str ());
    w.Key ("language");
    w.String ("python");
    w.Key ("understanding");
    w.String ("u");
    w.Key ("capability");
    w.StartObject ();
    w.EndObject ();
    w.EndObject ();
    w.EndObject ();

    agentos::LlmProxy proxy (1, 1);
    rapidjson::Document d;
    d.Parse (agentos::forge::code_reviewer (buf.GetString (), proxy).c_str ());
    if (!d.IsObject () || !d.HasMember ("reason"))
      return "(no verdict)";
    return d["reason"].GetString ();
  }

  // worker.py exits 1 after writing the error, so the verdict only carries
  // the exit code; the message is in result.json.
  std::string message () const
  {
    std::ifstream f (home_ / "forge" / "f" / "trial" / "result.json");
    std::string s ((std::istreambuf_iterator<char> (f)), {});
    rapidjson::Document d;
    if (d.Parse (s.c_str ()).HasParseError () || !d.HasMember ("error"))
      return "(no result.json)";
    return d["error"].GetString ();
  }
};

TEST_F (CodeReviewerSandboxTest, GeneratedCodeIsConfined)
{
  std::ofstream (home_ / "agentos.db.probe") << "x";
  const std::string impl = R"PY(
import os, socket

def run(task):
    leaks = []
    def probe(name, fn):
        try:
            fn()
            leaks.append(name)
        except OSError:
            pass
    out = ")PY" + outside_.string ()
                           + R"PY("
    home = os.environ["AGENTOS_HOME"]
    probe("read-outside", lambda: open(out + "/secret").read())
    probe("write-outside", lambda: open(out + "/new", "w"))
    probe("read-agentos-home", lambda: open(home + "/agentos.db.probe").read())
    probe("write-forge-dir", lambda: open(home + "/forge/f/forge.log", "a"))
    probe("symlink", lambda: os.symlink(out + "/secret",
                                        os.environ["AGENTOS_RUN_DIR"] + "/l"))
    srv = socket.socket()
    probe("tcp-bind", lambda: srv.bind(("127.0.0.1", 0)))
    if "leaked-key" in str(dict(os.environ)):
        leaks.append("api-key")
    open(os.environ["AGENTOS_RUN_DIR"] + "/own-file", "w").write("ok")
    raise Exception("leaks=" + ",".join(leaks))
)PY";
  const std::string reason = trial (impl);
  if (reason == "sandbox setup failed")
    GTEST_SKIP () << "worker sandbox (Landlock) unavailable here";
  EXPECT_EQ (reason, "worker exited with code 1");
  EXPECT_EQ (message (), "leaks=");
  EXPECT_FALSE (fs::exists (home_ / "layers" / "runs" / "forge-f"));
}
