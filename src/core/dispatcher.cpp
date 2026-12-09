#include "agentos/dispatcher.h"
#include "agentos/home_init.h"
#include "agentos/posix.h"
#include "agentos/sandbox.h"

#include <spdlog/spdlog.h>

#include <rapidjson/document.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

#include <fcntl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <csignal>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace agentos
{

  // ---------------------------------------------------------------------------
  // Path helpers (ADR-016)
  // ---------------------------------------------------------------------------

  fs::path Dispatcher::run_dir (const std::string &run_id)
  {
    return agentos_home () / "layers" / "runs" / run_id;
  }

  // Emit a run's output.log at warn level. Used for every failed run, not
  // only non-zero exits: a Worker that exits 0 but reports status=error (or
  // violates the result.json contract) usually left its traceback on stderr,
  // and without this it is visible only by opening the file by hand.
  static void warn_output_log (const std::string &run_id,
                               const fs::path &log_path)
  {
    std::ifstream lf (log_path);
    std::ostringstream ss;
    ss << lf.rdbuf ();
    spdlog::warn ("[dispatcher] run_id={} output.log:\n{}", run_id,
                  ss.str ());
  }

  fs::path Dispatcher::log_file (const std::string &run_id)
  {
    return agentos_home () / "logs" / "runs" / run_id / "output.log";
  }

  // ---------------------------------------------------------------------------
  // Interpreter selection
  // ---------------------------------------------------------------------------

  std::vector<std::string>
  Dispatcher::build_argv (const std::string &binary_path)
  {
    const fs::path p (binary_path);
    const std::string ext = p.extension ().string ();

    if (ext == ".py")
      return {"/usr/bin/env", "python3", binary_path};
    if (ext == ".scm")
      return {"/usr/bin/env", "guile", binary_path};
    // Native ELF binary — exec directly.
    return {binary_path};
  }

  void Dispatcher::set_reap_callback (ReapCallback cb)
  {
    std::lock_guard<std::mutex> lk (mutex_);
    reap_cb_ = std::move (cb);
  }

  // ---------------------------------------------------------------------------
  // reap — called by PeriodicExecutor every 5 seconds
  // ---------------------------------------------------------------------------

  void Dispatcher::reap ()
  {
    while (true)
    {
      int status = 0;
      pid_t pid = waitpid (-1, &status, WNOHANG);

      if (pid <= 0)
        break; // no more exited children

      const int exit_code = WIFEXITED (status) ? WEXITSTATUS (status) : -1;

      InFlight entry;
      ReapCallback cb;
      {
        std::lock_guard<std::mutex> lk (mutex_);
        auto it = in_flight_.find (static_cast<int> (pid));
        if (it == in_flight_.end ())
        {
          // Not our child (or already reaped) — ignore.
          continue;
        }
        entry = it->second;
        in_flight_.erase (it);
        cb = reap_cb_;
      }

      spdlog::info (
        "[dispatcher] reaped pid={} job_id={} run_id={} exit_code={}", pid,
        entry.job_id, entry.run_id, exit_code);

      // The Worker has exited: nothing it started may outlive it. Kill
      // any descendants still in its cgroup and remove the cgroup.
      cgroups_.destroy (entry.cgroup_path);
      channel_.close_run (entry.run_id);

      if (WIFSIGNALED (status))
      {
        const int sig = WTERMSIG (status);
        spdlog::warn ("[dispatcher] run_id={} killed by signal {} ({}){}",
                      entry.run_id, sig, strsignal (sig),
                      sig == SIGSYS ? " -- seccomp denied a syscall not in "
                                      "syscall_whitelist.h"
                                    : "");
      }

      if (exit_code != 0)
        warn_output_log (entry.run_id, log_file (entry.run_id));

      if (cb)
        cb (WorkerExited{entry.job_id, entry.run_id, entry.step_id, exit_code,
                         entry.job_dir, entry.run_dir});
    }
  }

  // ---------------------------------------------------------------------------
  // fork_exec
  // ---------------------------------------------------------------------------

  DispatchResult Dispatcher::fork_exec (const DispatchRequest &req)
  {
    if (req.job_id.empty ())
    {
      const std::string err = "job_id is required";
      spdlog::error ("[dispatcher] {}", err);
      return {false, -1, {}, {}, {}, err};
    }

    const fs::path job_path = agentos_home () / "jobs" / req.job_id;
    const fs::path run_path = run_dir (req.run_id);
    const fs::path log_path = log_file (req.run_id);

    // Ensure log directory exists.
    {
      std::error_code ec;
      fs::create_directories (log_path.parent_path (), ec);
      if (ec)
      {
        const std::string err = "cannot create log dir: " + ec.message ();
        spdlog::error ("[dispatcher] {}", err);
        return {false, -1, {}, {}, {}, err};
      }
    }

    // Ensure the per-job workspace exists.
    {
      std::error_code ec;
      fs::create_directories (job_path, ec);
      if (ec)
      {
        const std::string err = "cannot create job dir: " + ec.message ();
        spdlog::error ("[dispatcher] {}", err);
        return {false, -1, {}, {}, {}, err};
      }
    }

    // Ensure the per-run workspace exists.
    {
      std::error_code ec;
      fs::create_directories (run_path, ec);
      if (ec)
      {
        const std::string err = "cannot create run dir: " + ec.message ();
        spdlog::error ("[dispatcher] {}", err);
        return {false, -1, {}, {}, {}, err};
      }
    }

    // Validate binary path exists before fork.
    if (!fs::exists (req.binary_path))
    {
      const std::string err = "binary not found: " + req.binary_path;
      spdlog::error ("[dispatcher] {}", err);
      return {false, -1, {}, {}, {}, err};
    }

    // Open log file before fork — O_CLOEXEC so child dup2 controls it.
    int log_fd = open (log_path.c_str (),
                       O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (log_fd < 0)
    {
      const std::string err
        = std::string ("open log failed: ") + strerror (errno);
      spdlog::error ("[dispatcher] {}", err);
      return {false, -1, {}, {}, {}, err};
    }

    // Pipe for task_json → Worker stdin.
    int pipe_fds[2];
    if (pipe2 (pipe_fds, O_CLOEXEC) != 0)
    {
      const std::string err = std::string ("pipe2 failed: ") + strerror (errno);
      spdlog::error ("[dispatcher] {}", err);
      close (log_fd);
      return {false, -1, {}, {}, {}, err};
    }

    // ADR-042: the run's channel. The daemon keeps one end; the other
    // becomes fd 3 in the Worker.
    const int channel_child_fd = channel_.prepare (
      ChannelContext{req.run_id, req.job_id, req.step_id, req.user_id,
                     req.worker_id, job_path.string ()});
    if (channel_child_fd < 0)
    {
      const std::string err = "cannot create job channel";
      spdlog::error ("[dispatcher] {} for run {}", err, req.run_id);
      close (log_fd);
      close (pipe_fds[0]);
      close (pipe_fds[1]);
      return {false, -1, {}, {}, {}, err};
    }

    // ADR-015 Worker resource limits: the run's cgroup is created and its
    // limits written before fork; the child joins it before exec.
    const std::string cgroup_path = cgroups_.create (
      req.run_id, req.forge_generated ? limits_tier1_ : limits_tier0_);

    const pid_t pid = fork ();
    if (pid < 0)
    {
      const std::string err = std::string ("fork failed: ") + strerror (errno);
      spdlog::error ("[dispatcher] {}", err);
      cgroups_.destroy (cgroup_path);
      channel_.discard (req.run_id);
      close (log_fd);
      close (pipe_fds[0]);
      close (pipe_fds[1]);
      return {false, -1, {}, {}, {}, err};
    }

    if (pid == 0)
    {
      // ── Child process ───────────────────────────────────────────────────

      // stdin ← pipe read end
      if (dup2 (pipe_fds[0], STDIN_FILENO) < 0)
        _exit (1);

      // stdout + stderr → log file
      if (dup2 (log_fd, STDOUT_FILENO) < 0)
        _exit (1);
      if (dup2 (log_fd, STDERR_FILENO) < 0)
        _exit (1);

      // O_CLOEXEC handles cleanup of log_fd and pipe_fds on exec,
      // but close explicitly now since dup2 targets stay open.
      close (log_fd);
      close (pipe_fds[0]);
      close (pipe_fds[1]);

      // The daemon's own configuration and API keys stay in the daemon.
      // Must precede every setenv() below.
      scrub_worker_env (req.forge_generated);

      // ADR-042: the job channel is fd 3. dup2 clears FD_CLOEXEC on the
      // target; if the socket already is fd 3, clear it explicitly.
      if (channel_child_fd == kChannelFd)
        fcntl (kChannelFd, F_SETFD, 0);
      else
      {
        if (dup2 (channel_child_fd, kChannelFd) < 0)
          _exit (1);
        close (channel_child_fd);
      }
      setenv ("AGENTOS_CHANNEL_FD", std::to_string (kChannelFd).c_str (), 1);

      // ADR-028: the credential pipe is fd 4. The caller guarantees
      // cred_fd > kCredFd, so neither dup2 above can have clobbered it and
      // this dup2 always clears FD_CLOEXEC on the target.
      int first_closed_fd = kChannelFd + 1;
      if (req.cred_fd >= 0)
      {
        if (req.cred_fd <= kCredFd || dup2 (req.cred_fd, kCredFd) < 0)
          _exit (1);
        setenv ("AGENTOS_CRED_FD", std::to_string (kCredFd).c_str (), 1);
        first_closed_fd = kCredFd + 1;
      }

      // A Worker inherits exactly stdin, stdout, stderr, its channel and,
      // when granted, its credential fd. Close every other descriptor the
      // daemon had open, whether or not it was marked close-on-exec.
      syscall (SYS_close_range, first_closed_fd, ~0U, 0);

      // Tell the worker where to write result.json (ADR-016 Result File
      // Wire Format). setenv() only touches this process's own environ
      // array — no filesystem access, safe before the sandbox is applied.
      setenv ("AGENTOS_RUN_DIR", run_path.c_str (), 1);
      setenv ("AGENTOS_JOB_DIR", job_path.c_str (), 1);

      // Apply sandbox stack — must succeed before exec.
      if (!apply_child_sandbox (req, job_path.string (), run_path.string (),
                                cgroup_path))
        _exit (2);

      // Build argv and exec.
      auto argv_strs = build_argv (req.binary_path);
      std::vector<const char *> argv;
      argv.reserve (argv_strs.size () + 1);
      for (const auto &s : argv_strs)
        argv.push_back (s.c_str ());
      argv.push_back (nullptr);

      execvp (argv[0], const_cast<char *const *> (argv.data ()));

      // execvp only returns on failure.
      // stderr is already redirected to log, so write there.
      const int e = errno;
      const std::string msg = "[dispatcher:child] execvp("
                              + std::string (argv[0])
                              + ") failed: errno=" + std::to_string (e) + " ("
                              + strerror (e) + ")\n";
      write_full (STDERR_FILENO, msg.data (), msg.size ());
      _exit (3);
    }

    // ── Parent process
    // ────────────────────────────────────────────────────────

    close (log_fd);
    close (pipe_fds[0]); // child owns read end
    channel_.attach (req.run_id);

    // Write task_json; child reads from stdin until EOF.
    {
      const char *buf = req.task_json.c_str ();
      ssize_t left = static_cast<ssize_t> (req.task_json.size ());
      if (!write_full (pipe_fds[1], buf, left))
        spdlog::warn ("[dispatcher] write to child stdin failed: {}",
                      strerror (errno));
      close (pipe_fds[1]); // EOF — child's json.load(sys.stdin) can return
    }

    spdlog::info (
      "[dispatcher] forked job_id={} run_id={} pid={} step_id={} binary={}",
      req.job_id, req.run_id, pid, req.step_id, req.binary_path);

    // Record in-flight entry — protected by mutex (reap() runs on another
    // thread).
    {
      std::lock_guard<std::mutex> lk (mutex_);
      in_flight_[pid] = InFlight{req.job_id, req.run_id, req.step_id,
                                 job_path.string (), run_path.string (),
                                 cgroup_path};
    }

    return {
      true, pid, job_path.string (), run_path.string (), log_path.string (),
      {}};
  }

  // ---------------------------------------------------------------------------
  // collect
  // ---------------------------------------------------------------------------

  CollectResult Dispatcher::collect (const std::string &run_id,
                                     const std::string &run_dir_path,
                                     int exit_code)
  {
    // ADR-016 Result File Wire Format — collect() rules:
    //   exit_code != 0                     -> failed; result.json not read
    //   exit_code == 0, result.json absent -> failed (Worker Contract
    //   violation) exit_code == 0, status == "error"  -> failed; `error`
    //   becomes feedback exit_code == 0, status == "ok"     -> done; `result`
    //   field is returned
    //   exit_code == 0, status == "rejected" -> not ok, rejected = true,
    //   `result` returned; the Orchestrator applies ADR-031 §14
    if (exit_code != 0)
    {
      const std::string err
        = "worker exited with code " + std::to_string (exit_code);
      spdlog::warn ("[dispatcher] run_id={} {}", run_id, err);
      return {false, exit_code, {}, err};
    }

    const fs::path result_path = fs::path (run_dir_path) / "result.json";

    if (!fs::exists (result_path))
    {
      const std::string err = "result.json not found: " + result_path.string ();
      spdlog::warn ("[dispatcher] run_id={} {}", run_id, err);
      warn_output_log (run_id, log_file (run_id));
      return {false, exit_code, {}, err};
    }

    std::ifstream f (result_path);
    if (!f)
    {
      const std::string err
        = "cannot open result.json: " + result_path.string ();
      spdlog::error ("[dispatcher] run_id={} {}", run_id, err);
      warn_output_log (run_id, log_file (run_id));
      return {false, exit_code, {}, err};
    }

    std::ostringstream ss;
    ss << f.rdbuf ();
    const std::string raw = ss.str ();

    rapidjson::Document doc;
    if (doc.Parse (raw.c_str ()).HasParseError () || !doc.IsObject ()
        || !doc.HasMember ("status") || !doc["status"].IsString ())
    {
      const std::string err = "result.json is not a valid {status,result} "
                              "envelope: "
                              + result_path.string ();
      spdlog::error ("[dispatcher] run_id={} {}", run_id, err);
      warn_output_log (run_id, log_file (run_id));
      return {false, exit_code, {}, err};
    }

    const std::string status = doc["status"].GetString ();

    if (status == "error")
    {
      std::string err = "worker reported status=error";
      if (doc.HasMember ("error") && doc["error"].IsString ())
        err = doc["error"].GetString ();
      spdlog::warn ("[dispatcher] run_id={} worker-reported error: {}", run_id,
                    err);
      warn_output_log (run_id, log_file (run_id));
      CollectResult r{false, exit_code, {}, err};
      r.reported_error = true;
      return r;
    }

    if (status == "rejected")
    {
      rapidjson::StringBuffer rbuf;
      rapidjson::Writer<rapidjson::StringBuffer> rw (rbuf);
      if (doc.HasMember ("result"))
        doc["result"].Accept (rw);
      else
      {
        rapidjson::Value empty (rapidjson::kObjectType);
        empty.Accept (rw);
      }
      spdlog::info ("[dispatcher] collected run_id={} status=rejected", run_id);
      CollectResult r{false, exit_code, rbuf.GetString (),
                      "worker reported status=rejected"};
      r.rejected = true;
      return r;
    }

    if (status != "ok")
    {
      const std::string err = "result.json has unknown status: " + status;
      spdlog::error ("[dispatcher] run_id={} {}", run_id, err);
      warn_output_log (run_id, log_file (run_id));
      return {false, exit_code, {}, err};
    }

    // status == "ok": serialise the `result` field alone — output_schema
    // (ADR-019) describes result.json.result, not the envelope.
    rapidjson::StringBuffer buf;
    rapidjson::Writer<rapidjson::StringBuffer> writer (buf);
    if (doc.HasMember ("result"))
      doc["result"].Accept (writer);
    else
    {
      rapidjson::Value empty (rapidjson::kObjectType);
      empty.Accept (writer);
    }

    spdlog::info ("[dispatcher] collected run_id={} exit_code={} status=ok",
                  run_id, exit_code);
    return {true, exit_code, buf.GetString (), {}};
  }

  // ---------------------------------------------------------------------------
  // apply_child_sandbox
  // ---------------------------------------------------------------------------

  bool Dispatcher::apply_child_sandbox (const DispatchRequest &req,
                                        const std::string &job_dir,
                                        const std::string &run_dir_path,
                                        const std::string &cgroup_path)
  {
    return apply_worker_sandbox (
      job_dir, run_dir_path, req.worker_id, req.fs_read, req.fs_write,
      req.tcp_connect_ports, req.network, req.gpu, req.run_id, cgroup_path);
  }

  void Dispatcher::set_channel_request_callback (
    ChannelServer::RequestCallback cb)
  {
    channel_.set_request_callback (std::move (cb));
  }

  void Dispatcher::channel_send (const std::string &run_id,
                                 const std::string &message)
  {
    channel_.send (run_id, message);
  }

  void Dispatcher::init_resource_limits (const WorkerLimits &tier0,
                                         const WorkerLimits &tier1)
  {
    limits_tier0_ = tier0;
    limits_tier1_ = tier1;
    cgroups_.init ();
  }

} // namespace agentos
