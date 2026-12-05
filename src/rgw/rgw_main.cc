// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:nil -*-
// vim: ts=8 sw=2 sts=2 expandtab ft=cpp

#include <condition_variable>
#include <mutex>
#include <thread>
#include <boost/intrusive/list.hpp>
#include "common/admin_socket.h"
#include "common/cmdparse.h"
#include "common/ceph_argparse.h"
#include "common/keyring.h"
#include "global/global_init.h"
#include "global/signal_handler.h"
#include "common/config.h"
#include "common/errno.h"
#include "common/Timer.h"
#include "common/TracepointProvider.h"
#include "include/str_list.h"
#include "perfglue/heap_profiler.h"
#include "rgw_main.h"
#include "rgw_signal.h"
#include "rgw_common.h"
#include "rgw_lib.h"
#include "rgw_log.h"

#ifdef HAVE_SYS_PRCTL_H
#include <sys/prctl.h>
#endif

using namespace std;

static constexpr auto dout_subsys = ceph_subsys_rgw;

static sig_t sighandler_alrm;

static void godown_alarm(int signum)
{
  _exit(0);
}

class C_InitTimeout : public Context {
public:
  C_InitTimeout() {}
  void finish(int r) override {
    derr << "Initialization timeout, failed to initialize" << dendl;
    exit(1);
  }
};

using TOPNSPC::common::cmd_getval;

namespace {

class RGWHeapProfilerHook : public AdminSocketHook {
public:
  int call(std::string_view command,
	   const cmdmap_t& cmdmap,
	   const ceph::buffer::list&,
	   ceph::Formatter*,
	   std::ostream& errss,
	   ceph::buffer::list& out) override {
    if (!ceph_using_tcmalloc()) {
      errss << "not using tcmalloc";
      return -EOPNOTSUPP;
    }
    string heapcmd;
    if (!cmd_getval(cmdmap, "heapcmd", heapcmd)) {
      errss << "unable to get value for command \"heap\"";
      return -EINVAL;
    }
    vector<string> cmd_vec;
    get_str_vec(heapcmd, cmd_vec);
    string value;
    if (cmd_getval(cmdmap, "value", value)) {
      cmd_vec.push_back(value);
    }
    ostringstream ss;
    ceph_heap_profiler_handle_command(cmd_vec, ss);
    out.append(ss.str());
    return 0;
  }
};

/* The tcmalloc heap profiler's admin socket command and the periodic release
 * of free tcmalloc memory.  They belong to the executable, which chose the
 * allocator:  librgw is loaded into processes that choose their own, so
 * nothing in rgw_a may reference tcmalloc. */
class HeapProfiler {
  const DoutPrefixProvider* dpp;
  RGWHeapProfilerHook* heap_profiler_hook{nullptr};
  std::jthread heap_releaser;

public:
  explicit HeapProfiler(const DoutPrefixProvider* dpp) : dpp(dpp) {}
  ~HeapProfiler() { shutdown(); }

  void init_hook() {
    ceph_heap_profiler_init();
    heap_profiler_hook = new RGWHeapProfilerHook();
    int r = g_ceph_context->get_admin_socket()->register_command(
      "heap "
      "name=heapcmd,type=CephChoices,strings="
      "dump|start_profiler|stop_profiler|release|get_release_rate|set_release_rate|stats "
      "name=value,type=CephString,req=false",
      heap_profiler_hook,
      "show heap usage info (available only if compiled with tcmalloc)");
    if (r < 0) {
      delete heap_profiler_hook;
      heap_profiler_hook = nullptr;
    }
  }

  void init_release() {
    if (!ceph_using_tcmalloc()) {
      return;
    }
    heap_releaser = std::jthread([dpp = dpp] (std::stop_token stop) {
      ceph_pthread_setname("rgw_heap_rel");
      std::mutex mutex;
      std::condition_variable_any cond;
      std::unique_lock lock{mutex};
      while (!stop.stop_requested()) {
        // re-read every pass so it can be changed at runtime; 0 disables
        const auto interval = g_conf().get_val<std::chrono::seconds>(
            "rgw_heap_release_interval");
        if (interval.count()) {
          const uint64_t bytes = g_conf().get_val<Option::size_t>(
              "rgw_heap_release_bytes");
          // memory handed back to the OS has to be faulted in again when it is
          // reused, so only make a pass once a full pass's worth is free
          size_t free_bytes = 0;
          if (bytes &&
              ceph_heap_get_numeric_property("tcmalloc.pageheap_free_bytes",
                                             &free_bytes) &&
              free_bytes < bytes) {
            ldpp_dout(dpp, 20) << "not releasing tcmalloc memory: " << free_bytes
                               << " bytes free in page heap, below "
                               << bytes << dendl;
          } else {
            ldpp_dout(dpp, 20) << "releasing free tcmalloc memory, "
                               << free_bytes << " bytes free in page heap"
                               << dendl;
            if (bytes) {
              ceph_heap_release_to_system(bytes);
            } else {
              ceph_heap_release_free_memory();
            }
          }
        }
        cond.wait_for(lock, stop, std::max(interval, std::chrono::seconds(1)),
                      [] { return false; });
      }
    });
  }

  // idempotent
  void shutdown() {
    heap_releaser = std::jthread{};
    if (heap_profiler_hook) {
      g_ceph_context->get_admin_socket()->unregister_commands(heap_profiler_hook);
      delete heap_profiler_hook;
      heap_profiler_hook = nullptr;
    }
  }
};

} // anonymous namespace

static int usage()
{
  cout << "usage: radosgw [options...]" << std::endl;
  cout << "options:\n";
  cout << "  --rgw-region=<region>     region in which radosgw runs\n";
  cout << "  --rgw-zone=<zone>         zone in which radosgw runs\n";
  cout << "  --rgw-socket-path=<path>  specify a unix domain socket path\n";
  cout << "  -m monaddress[:port]      connect to specified monitor\n";
  cout << "  --keyring=<path>          path to radosgw keyring\n";
  cout << "  --logfile=<logfile>       file to log debug output\n";
  cout << "  --debug-rgw=<log-level>/<memory-level>  set radosgw debug level\n";
  generic_server_usage();

  return 0;
}

/*
 * start up the RADOS connection and then handle HTTP messages as they come in
 *
 * This has an uncaught exception. Even if the exception is caught, the program
 * would need to be terminated, so the warning is simply suppressed.
 */
// coverity[root_function:SUPPRESS]
int main(int argc, char *argv[])
{ 
  int r{0};

  // dout() messages will be sent to stderr, but FCGX wants messages on stdout
  // Redirect stderr to stdout.
  TEMP_FAILURE_RETRY(close(STDERR_FILENO));
  if (TEMP_FAILURE_RETRY(dup2(STDOUT_FILENO, STDERR_FILENO)) < 0) {
    int err = errno;
    cout << "failed to redirect stderr to stdout: " << cpp_strerror(err)
         << std::endl;
    return ENOSYS;
  }

  /* alternative default for module */
  map<std::string,std::string> defaults = {
    { "debug_rgw", "1/5" },
    { "keyring", "$rgw_data/keyring" },
    { "objecter_inflight_ops", "24576" },
    // require a secure mon connection by default
    { "ms_mon_client_mode", "secure" },
    { "auth_client_required", "cephx" }
  };

  auto args = argv_to_vec(argc, argv);
  if (args.empty()) {
    cerr << argv[0] << ": -h or --help for usage" << std::endl;
    exit(1);
  }
  if (ceph_argparse_need_usage(args)) {
    usage();
    exit(0);
  }

  int flags = CINIT_FLAG_UNPRIVILEGED_DAEMON_DEFAULTS;
  // Prevent global_init() from dropping permissions until frontends can bind
  // privileged ports
  flags |= CINIT_FLAG_DEFER_DROP_PRIVILEGES;

  auto cct = rgw_global_init(&defaults, args, CEPH_ENTITY_TYPE_CLIENT,
			     CODE_ENVIRONMENT_DAEMON, flags);

  DoutPrefix dp(cct.get(), dout_subsys, "rgw main: ");
  rgw::AppMain main(&dp);
  HeapProfiler heap_profiler(&dp);

#if defined(__linux__)
  // defined in keyring.cc under the same guard
  LinuxKeyringSecret::initialize_process_keyring();
#else
  ldpp_dout(&dp, 0) << "the Linux kernel keyring is not available on this "
		    << "platform, so the SSE-KMS key cache is disabled" << dendl;
#endif

  main.init_frontends1(rgw::InstanceType::Daemon, rgw::ProtocolType::HTTP_S3);
  main.init_numa();

  if (g_conf()->daemonize) {
    global_init_daemonize(g_ceph_context);
  }
  ceph::mutex mutex = ceph::make_mutex("main");
  SafeTimer init_timer(g_ceph_context, mutex);
  init_timer.init();
  mutex.lock();
  init_timer.add_event_after(g_conf()->rgw_init_timeout, new C_InitTimeout);
  mutex.unlock();

  common_init_finish(g_ceph_context);

  if (g_ceph_context->_conf->rgw_non_md5_etag) {
    derr << "rgw_non_md5_etag is enabled -- PutObject/UploadPart will not "
            "compute content MD5. ETags are dashed non-MD5 (nsfs: mtime-ino "
            "from inode; others: mtime-req from request id); "
            "AWS SDKs will not validate them as MD5, and Content-MD5 is ignored."
         << dendl;
  }

  init_async_signal_handler();

  /* XXXX check locations thru sighandler_alrm */
  register_async_signal_handler(SIGHUP, rgw::signal::sighup_handler);
  r = rgw::signal::signal_fd_init();
  if (r < 0) {
    derr << "ERROR: unable to initialize signal fds" << dendl;
  exit(1);
  }

  register_async_signal_handler(SIGTERM, rgw::signal::handle_sigterm);
  register_async_signal_handler(SIGINT, rgw::signal::handle_sigterm);
  register_async_signal_handler(SIGUSR1, rgw::signal::handle_sigterm);
  register_async_signal_handler(SIGXFSZ, rgw::signal::sig_handler_noop);
  sighandler_alrm = signal(SIGALRM, godown_alarm);

  main.init_perfcounters();
  heap_profiler.init_hook();
  heap_profiler.init_release();
  main.init_http_clients();

  r = main.init_storage();
  if (r < 0) {
    mutex.lock();
    init_timer.cancel_all_events();
    init_timer.shutdown();
    mutex.unlock();

    derr << "Couldn't init storage provider (RADOS)" << dendl;
    return -r;
  }

  main.cond_init_apis();

  mutex.lock();
  init_timer.cancel_all_events();
  init_timer.shutdown();
  mutex.unlock();

  main.init_ldap();
  main.init_opslog();
  main.init_tracepoints();
  main.init_lua();
  main.init_kms_cache();
#ifdef WITH_RADOSGW_LANCEDB
  main.init_s3vector();
#endif
#ifdef WITH_RADOSGW_RADOS
  main.init_dedup();
  main.init_fsio();
#endif
  r = main.init_frontends2(nullptr /* RGWLib */);
  if (r != 0) {
    derr << "ERROR:  initialize frontend fail, r = " << r << dendl;
    heap_profiler.shutdown();
    main.shutdown();
    return r;
  }

#if defined(HAVE_SYS_PRCTL_H)
  if (prctl(PR_SET_DUMPABLE, 1) == -1) {
    cerr << "warning: unable to set dumpable flag: " << cpp_strerror(errno) << std::endl;
  }
#endif

  rgw::signal::wait_shutdown();

  derr << "shutting down" << dendl;

  const auto finalize_async_signals = []() {
    unregister_async_signal_handler(SIGHUP, rgw::signal::sighup_handler);
    unregister_async_signal_handler(SIGTERM, rgw::signal::handle_sigterm);
    unregister_async_signal_handler(SIGINT, rgw::signal::handle_sigterm);
    unregister_async_signal_handler(SIGUSR1, rgw::signal::handle_sigterm);
    unregister_async_signal_handler(SIGXFSZ, rgw::signal::sig_handler_noop);
    shutdown_async_signal_handler();
  };

  heap_profiler.shutdown();
  main.shutdown(finalize_async_signals);

  dout(1) << "final shutdown" << dendl;

  rgw::signal::signal_fd_finalize();

  return 0;
} /* main(int argc, char* argv[]) */
