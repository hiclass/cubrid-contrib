/*
 * Copyright 2016 CUBRID Corporation
 *
 *  Licensed under the Apache License, Version 2.0 (the "License");
 *  you may not use this file except in compliance with the License.
 *  You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 *  Unless required by applicable law or agreed to in writing, software
 *  distributed under the License is distributed on an "AS IS" BASIS,
 *  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 *  See the License for the specific language governing permissions and
 *  limitations under the License.
 */

#include "monitor/ProcessMonitor.hpp"
#include "core/DatabaseConfig.hpp"
#include "core/FormatUtil.hpp"
#include "ondisk/CubridHeaders.hpp"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <grp.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace cub_volmap
{
  namespace
  {
    const char *const kUtilNames[] = {
      "backupdb", "restoredb", "checkdb", "compactdb", "vacuumdb", "loaddb", "unloaddb", "addvoldb",
      "optimizedb", "copydb", "deletedb", "renamedb", "diagdb", nullptr
    };

    const char *const kHiddenHolder = "the active log is locked by a process that is not visible from here";
    const char *const kUnknownHolder
	= "the active log is locked by a process that is neither cub_server nor a known utility of this database";

    enum class FdMatchResult
    {
      NotFound,
      Matched,
      Denied
    };

    FdMatchResult processHoldsAny (pid_t pid, const std::vector<FileId> &files)
    {
      char dirPath[64];
      std::snprintf (dirPath, sizeof (dirPath), "/proc/%ld/fd", static_cast<long> (pid));
      DIR *d = opendir (dirPath);
      if (d == nullptr)
	{
	  return (errno == EACCES || errno == EPERM) ? FdMatchResult::Denied : FdMatchResult::NotFound;
	}
      const int dfd = dirfd (d);
      FdMatchResult res = FdMatchResult::NotFound;
      struct dirent *de = nullptr;
      while ((de = readdir (d)) != nullptr)
	{
	  if (de->d_name[0] == '.')
	    {
	      continue;
	    }
	  struct stat fst{};
	  if (fstatat (dfd, de->d_name, &fst, 0) == 0
	      && std::find (files.begin (), files.end (), FileId{fst.st_dev, fst.st_ino}) != files.end ())
	    {
	      res = FdMatchResult::Matched;
	      break;
	    }
	}
      closedir (d);
      return res;
    }

    /* Directory of /proc/<pid>/exe; empty when it cannot be read. */
    std::string exeDir (pid_t pid)
    {
      char path[64], buf[PATH_MAX];
      std::snprintf (path, sizeof (path), "/proc/%ld/exe", static_cast<long> (pid));
      const ssize_t n = readlink (path, buf, sizeof (buf));
      const std::string s (buf, n > 0 ? static_cast<size_t> (n) : 0);
      const size_t slash = s.rfind ('/');
      return (slash == std::string::npos) ? "" : s.substr (0, slash);
    }

    /* Field 22 of /proc/<pid>/stat; rest starts right after the command name. -1 when it is not there. */
    long long statStarttime (const char *rest)
    {
      const char *p = rest;
      for (int field = 3; *p != '\0'; field++)
	{
	  while (*p == ' ')
	    {
	      p++;
	    }
	  if (field == 22)
	    {
	      return std::atoll (p);
	    }
	  while (*p != '\0' && *p != ' ')
	    {
	      p++;
	    }
	}
      return -1;
    }
  }

  int ProcessMonitor::readCmdline (pid_t pid, char *buf, size_t bufsz, char **argv, int maxargv, bool &deniedOut)
  {
    char path[64];
    std::snprintf (path, sizeof (path), "/proc/%ld/cmdline", static_cast<long> (pid));
    const int fd = open (path, O_RDONLY);
    if (fd < 0)
      {
	if (errno == EACCES || errno == EPERM)
	  {
	    deniedOut = true;
	  }
	return 0;
      }
    const ssize_t n = read (fd, buf, bufsz - 1);
    const int readErr = errno;
    close (fd);
    if (n <= 0)
      {
	if (n < 0 && (readErr == EACCES || readErr == EPERM))
	  {
	    deniedOut = true;
	  }
	return 0;
      }
    buf[n] = '\0';
    int argc = 0;
    for (size_t i = 0; i < static_cast<size_t> (n) && argc < maxargv; i++)
      {
	if (i == 0 || buf[i - 1] == '\0')
	  {
	    argv[argc++] = buf + i;
	  }
      }
    return argc;
  }

  bool ProcessMonitor::readProcStarttime (pid_t pid, long long &startOut, std::string &commOut, bool &deniedOut)
  {
    startOut = -1;
    char path[64], line[1024];
    std::snprintf (path, sizeof (path), "/proc/%ld/stat", static_cast<long> (pid));
    const int fd = open (path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
      {
	if (errno == EACCES || errno == EPERM)
	  {
	    deniedOut = true;
	  }
	return false;
      }
    const ssize_t n = read (fd, line, sizeof (line) - 1);
    const int readErr = errno;
    close (fd);
    if (n <= 0)
      {
	if (n < 0 && (readErr == EACCES || readErr == EPERM))
	  {
	    deniedOut = true;
	  }
	return false;
      }
    line[n] = '\0';
    const char *p = std::strrchr (line, ')');
    if (p == nullptr)
      {
	return false;
      }
    const char *const open0 = std::strchr (line, '(');
    if (open0 != nullptr && open0 < p)
      {
	commOut.assign (open0 + 1, p);
      }
    startOut = statStarttime (p + 1);
    return startOut >= 0;
  }

  long ProcessMonitor::readProcessElapsed (pid_t pid)
  {
    double uptime = -1.0;
    FILE *f = std::fopen ("/proc/uptime", "r");
    if (f != nullptr)
      {
	if (std::fscanf (f, "%lf", &uptime) != 1)
	  {
	    uptime = -1.0;
	  }
	std::fclose (f);
      }

    char path[64], line[1024];
    std::snprintf (path, sizeof (path), "/proc/%ld/stat", static_cast<long> (pid));
    f = std::fopen (path, "r");
    if (f == nullptr || std::fgets (line, sizeof (line), f) == nullptr)
      {
	if (f != nullptr)
	  {
	    std::fclose (f);
	  }
	return -1;
      }
    std::fclose (f);

    const char *p = std::strrchr (line, ')');
    if (p == nullptr)
      {
	return -1;
      }
    p++;
    long long start = -1;
    for (int field = 3; *p != '\0'; field++)
      {
	while (*p == ' ')
	  {
	    p++;
	  }
	if (field == 22)
	  {
	    start = std::atoll (p);
	    break;
	  }
	while (*p != '\0' && *p != ' ')
	  {
	    p++;
	  }
      }
    if (start < 0 || uptime < 0)
      {
	return -1;
      }
    return static_cast<long> (uptime - static_cast<double> (start) / static_cast<double> (sysconf (_SC_CLK_TCK)));
  }

  namespace
  {
    bool readLastNsPid (pid_t pid, long &nsPidOut)
    {
      char path[64];
      std::snprintf (path, sizeof (path), "/proc/%ld/status", static_cast<long> (pid));
      FILE *f = std::fopen (path, "r");
      if (f == nullptr)
	{
	  return false;
	}
      char line[512];
      bool foundLine = false;
      long lastPid = -1;
      bool valid = true;
      while (std::fgets (line, sizeof (line), f) != nullptr)
	{
	  if (std::strncmp (line, "NSpid:", 6) == 0)
	    {
	      foundLine = true;
	      const char *p = line + 6;
	      bool any = false;
	      while (*p != '\0')
		{
		  while (*p == ' ' || *p == '\t')
		    {
		      p++;
		    }
		  if (*p == '\0' || *p == '\n')
		    {
		      break;
		    }
		  char *end = nullptr;
		  errno = 0;
		  const long v = std::strtol (p, &end, 10);
		  if (errno != 0 || end == p || v <= 0 || (*end != ' ' && *end != '\t' && *end != '\n' && *end != '\0'))
		    {
		      valid = false;
		      break;
		    }
		  lastPid = v;
		  any = true;
		  p = end;
		}
	      if (!any)
		{
		  valid = false;
		}
	      break;
	    }
	}
      std::fclose (f);
      if (!foundLine)
	{
	  /* Older kernels (< 4.1) do not expose NSpid: in /proc/<pid>/status; fall back to host PID. */
	  nsPidOut = static_cast<long> (pid);
	  return true;
	}
      if (!valid || lastPid <= 0)
	{
	  return false;
	}
      nsPidOut = lastPid;
      return true;
    }
  } // namespace

  int ProcessMonitor::isServerRegistered (pid_t pid)
  {
    long nsPid = -1;
    if (!readLastNsPid (pid, nsPid))
      {
	return -1;
      }
    char path[64];
    std::snprintf (path, sizeof (path), "/proc/%ld/net/unix", static_cast<long> (pid));
    FILE *f = std::fopen (path, "r");
    if (f == nullptr)
      {
	return -1;
      }
    char want[64], line[1024];
    std::snprintf (want, sizeof (want), "cubrid_tcp_setup_server%ld", nsPid);
    const size_t wl = std::strlen (want);
    bool found = false;
    while (!found && std::fgets (line, sizeof (line), f) != nullptr)
      {
	const char *hit = std::strstr (line, want);
	found = (hit != nullptr && (hit[wl] == '\n' || hit[wl] == '\0' || hit[wl] == ' '));
      }
    std::fclose (f);
    return found ? 1 : 0;
  }

  namespace
  {
    struct UtilOptSpec
    {
      const char *name;
      const char *shortValOpts;
      const char *const *longValOpts;
    };

    const char *const kBackupdbLong[] = {
      "--dba-password", "--destination-path", "--level", "--output-file", "--sleep-msecs", "--thread-count", nullptr
    };
    const char *const kRestoredbLong[] = {
      "--backup-file-path", "--keys-file-path", "--level", "--output-file", "--up-to-date", nullptr
    };
    const char *const kCheckdbLong[] = {"--dba-password", "--index-name", "--input-file", nullptr};
    const char *const kCompactdbLong[] = {
      "--Instance-lock-timeout", "--class-lock-timeout", "--dba-password", "--input-class-file",
      "--pages-commited-once", nullptr
    };
    const char *const kVacuumdbLong[] = {"--dba-password", "--output-file", nullptr};
    const char *const kLoaddbLong[] = {
      "--data-file", "--error-control-file", "--estimated-size", "--ignore-class-file", "--index-file",
      "--password", "--periodic-commit", "--schema-file", "--schema-file-list", "--table", "--trigger-file",
      "--user", nullptr
    };
    const char *const kUnloaddbLong[] = {
      "--cached-pages", "--data-format", "--estimated-size", "--fetcher-count", "--hash-file",
      "--input-class-file", "--lo-count", "--output-path", "--output-prefix", "--password", "--process",
      "--read-ahead-sectors", "--sampling-test", "--thread-count", "--use-request-pages", "--use-string-buffer",
      "--user", nullptr
    };
    const char *const kAddvoldbLong[] = {
      "--comment", "--db-volume-size", "--dba-password", "--file-path", "--max-writesize-in-sec",
      "--purpose", "--voltype", "--volume-name", nullptr
    };
    const char *const kOptimizedbLong[] = {"--class-name", "--no-histogram-classes", nullptr};
    const char *const kCopydbLong[] = {
      "--control-file", "--extended-volume-path", "--file-path", "--lob-base-path", "--lobfile-base-path",
      "--log-path", "--server-name", nullptr
    };
    const char *const kDeletedbLong[] = {"--output-file", nullptr};
    const char *const kRenamedbLong[] = {"--control-file", "--extended-volume-path", nullptr};
    const char *const kDiagdbLong[] = {"--class-name", "--dump-type", "--input-file", "--output-file", nullptr};

    /* Per-utility value options extracted from CUBRID 10.1-11.5 utility.h / util_admin.c. */
    const UtilOptSpec kUtilOptSpecs[] = {
      {"backupdb", "Dlopt", kBackupdbLong},
      {"restoredb", "Bdklo", kRestoredbLong},
      {"checkdb", "Iip", kCheckdbLong},
      {"compactdb", "Icip", kCompactdbLong},
      {"vacuumdb", "op", kVacuumdbLong},
      {"loaddb", "cdeipstu", kLoaddbLong},
      {"unloaddb", "Oiptu", kUnloaddbLong},
      {"addvoldb", "Fnpt", kAddvoldbLong},
      {"optimizedb", "n", kOptimizedbLong},
      {"copydb", "BEFLi", kCopydbLong},
      {"deletedb", "o", kDeletedbLong},
      {"renamedb", "Ei", kRenamedbLong},
      {"diagdb", "dino", kDiagdbLong},
    };

    bool isValueOption (const char *utilName, const char *arg) noexcept
    {
      if (utilName == nullptr || arg == nullptr || arg[0] != '-' || arg[1] == '\0')
	{
	  return false;
	}
      const UtilOptSpec *spec = nullptr;
      for (const auto &entry : kUtilOptSpecs)
	{
	  if (std::strcmp (entry.name, utilName) == 0)
	    {
	      spec = &entry;
	      break;
	    }
	}
      if (spec == nullptr)
	{
	  return false;
	}
      if (arg[1] != '-')
	{
	  return arg[2] == '\0' && std::strchr (spec->shortValOpts, arg[1]) != nullptr;
	}
      for (int i = 0; spec->longValOpts[i] != nullptr; i++)
	{
	  if (std::strcmp (arg, spec->longValOpts[i]) == 0)
	    {
	      return true;
	    }
	}
      return false;
    }

    /* opt in "-S" or among joined ones as in "-vS"; what follows an option with a value is its value. */
    bool hasShortOption (const char *utilName, const char *arg, char opt) noexcept
    {
      if (arg[0] != '-' || arg[1] == '-')
	{
	  return false;
	}
      for (const char *p = arg + 1; *p != '\0'; p++)
	{
	  const char one[3] = {'-', *p, '\0'};
	  if (*p == opt)
	    {
	      return true;
	    }
	  if (isValueOption (utilName, one))
	    {
	      break;
	    }
	}
      return false;
    }

    void scanProcOptions (const std::string &opts, bool &restricted, long &gidOut)
    {
      size_t pos = 0;
      while (pos <= opts.size ())
	{
	  size_t comma = opts.find (',', pos);
	  if (comma == std::string::npos)
	    {
	      comma = opts.size ();
	    }
	  const std::string tok = opts.substr (pos, comma - pos);
	  if (tok == "hidepid=0" || tok == "hidepid=off")
	    {
	      restricted = false;
	    }
	  else if (tok == "hidepid=1" || tok == "hidepid=2" || tok == "hidepid=invisible"
		   || tok == "hidepid=noaccess" || tok == "hidepid=ptraceable")
	    {
	      restricted = true;
	    }
	  else if (tok.compare (0, 4, "gid=") == 0)
	    {
	      char *end = nullptr;
	      const long v = std::strtol (tok.c_str () + 4, &end, 10);
	      if (end != tok.c_str () + 4 && *end == '\0' && v >= 0)
		{
		  gidOut = v;
		}
	    }
	  if (comma == opts.size ())
	    {
	      break;
	    }
	  pos = comma + 1;
	}
    }

    bool callerInGroup (gid_t targetGid)
    {
      if (getegid () == targetGid)
	{
	  return true;
	}
      const int ng = getgroups (0, nullptr);
      if (ng <= 0)
	{
	  return false;
	}
      std::vector<gid_t> gids (static_cast<size_t> (ng));
      const int got = getgroups (ng, gids.data ());
      for (int i = 0; i < got; i++)
	{
	  if (gids[static_cast<size_t> (i)] == targetGid)
	    {
	      return true;
	    }
	}
      return false;
    }

    bool isProcHidePidRestricted ()
    {
      FILE *f = std::fopen ("/proc/self/mountinfo", "r");
      if (f == nullptr)
	{
	  return false;
	}
      bool foundProc = false;
      bool restricted = false;
      long procGid = -1;
      char line[4096];
      while (std::fgets (line, sizeof (line), f) != nullptr)
	{
	  std::string s (line);
	  if (!s.empty () && s.back () == '\n')
	    {
	      s.pop_back ();
	    }
	  const size_t sep = s.find (" - ");
	  if (sep == std::string::npos)
	    {
	      continue;
	    }
	  const std::string left = s.substr (0, sep);
	  const std::string right = s.substr (sep + 3);

	  // Split right half: fstype source super_options
	  std::vector<std::string> rfields;
	  for (size_t i = 0; i < right.size ();)
	    {
	      while (i < right.size () && right[i] == ' ')
		{
		  i++;
		}
	      if (i >= right.size ())
		{
		  break;
		}
	      size_t j = right.find (' ', i);
	      if (j == std::string::npos)
		{
		  j = right.size ();
		}
	      rfields.push_back (right.substr (i, j - i));
	      i = j;
	    }
	  if (rfields.size () < 3 || rfields[0] != "proc")
	    {
	      continue;
	    }

	  // Split left half: id parent dev root mount_point mount_options ...
	  std::vector<std::string> lfields;
	  for (size_t i = 0; i < left.size () && lfields.size () < 6;)
	    {
	      while (i < left.size () && left[i] == ' ')
		{
		  i++;
		}
	      if (i >= left.size ())
		{
		  break;
		}
	      size_t j = left.find (' ', i);
	      if (j == std::string::npos)
		{
		  j = left.size ();
		}
	      lfields.push_back (left.substr (i, j - i));
	      i = j;
	    }
	  if (lfields.size () < 6 || lfields[4] != "/proc")
	    {
	      continue;
	    }

	  // The active /proc mount is the last matching entry in mountinfo.
	  foundProc = true;
	  restricted = false;
	  procGid = -1;
	  scanProcOptions (lfields[5], restricted, procGid);
	  scanProcOptions (rfields[2], restricted, procGid);
	}
      std::fclose (f);
      if (!foundProc || !restricted)
	{
	  return false;
	}
      if (procGid >= 0 && callerInGroup (static_cast<gid_t> (procGid)))
	{
	  return false;
	}
      return true;
    }

    /* Index in kUtilNames when the command line runs a utility on dbName, else -1. */
    /* True for a utility that opens the volumes itself: standalone only (util_admin.c SA_ONLY), or -S. */
    bool isStandaloneUtility (int argc, char **argv)
    {
      for (const char *nm : {"restoredb", "optimizedb", "copydb", "deletedb", "renamedb", "diagdb"})
	{
	  if (std::strcmp (argv[1], nm) == 0)
	    {
	      return true;
	    }
	}
      for (int k = 2; k < argc && std::strcmp (argv[k], "--") != 0; k++)
	{
	  if (isValueOption (argv[1], argv[k]))
	    {
	      k++;
	    }
	  else if (std::strcmp (argv[k], "--SA-mode") == 0 || hasShortOption (argv[1], argv[k], 'S'))
	    {
	      return true;
	    }
	}
      return false;
    }

    int utilityOnDb (int argc, char **argv, const std::string &dbName)
    {
      const char *const a0 = FormatUtil::basenameOf (argv[0]);
      if (std::strcmp (a0, "cub_admin") != 0 && std::strcmp (a0, "cubrid") != 0)
	{
	  return -1;
	}
      int ui = 0;
      for (; kUtilNames[ui] != nullptr; ui++)
	{
	  if (std::strcmp (argv[1], kUtilNames[ui]) == 0)
	    {
	      break;
	    }
	}
      if (kUtilNames[ui] == nullptr)
	{
	  return -1;
	}
      bool endOfOpts = false;
      for (int k = 2; k < argc; k++)
	{
	  if (!endOfOpts && std::strcmp (argv[k], "--") == 0)
	    {
	      endOfOpts = true;
	      continue;
	    }
	  if (!endOfOpts && isValueOption (kUtilNames[ui], argv[k]))
	    {
	      k++;
	      continue;
	    }
	  if ((endOfOpts || argv[k][0] != '-')
	      && (dbName == argv[k]
		  || (std::strncmp (argv[k], dbName.c_str (), dbName.size ()) == 0
		      && argv[k][dbName.size ()] == '@')))
	    {
	      return ui;
	    }
	}
      return -1;
    }
  } // namespace

  /* What one scan has found so far. */
  struct ProcessMonitor::ScanPass
  {
    struct UtilCand
    {
      pid_t pid;
      int utilIdx;	/* in kUtilNames */
      bool standalone;
    };

    DIR *proc = nullptr;
    ProcessSnapshot np;
    bool sawProcDenied = false;
    std::vector<CandKey> serverCands;
    std::vector<UtilCand> utilCands;
    std::vector<FileId> files;		/* the active log first, when it can be opened */
    bool logSeen = false;
    long long serverStarttime = -1;

    void addCandidate (pid_t pid, const CachedProcEntry &ent)
    {
      if (ent.isServer)
	{
	  serverCands.push_back (CandKey{pid, ent.starttime, ent.sameName});
	}
      else if (ent.utilIdx >= 0)
	{
	  utilCands.push_back (UtilCand{pid, ent.utilIdx, ent.standalone});
	}
    }

    void attribute (pid_t pid)
    {
      for (const auto &c : serverCands)
	{
	  if (c.pid == pid)
	    {
	      np.serverPid = pid;
	      serverStarttime = c.starttime;
	    }
	}
    }
  };

  void ProcessMonitor::resetCaches (const std::string &dbName)
  {
    cachedDbName_ = dbName;
    procCache_.clear ();
    lastRegPid_ = 0;
    lastRegStarttime_ = -1;
    lastRegResult_ = 0;
    regAge_ = 0;
    lastFdFiles_.clear ();
    lastFdCands_.clear ();
    lastFdMatchedPid_ = 0;
  }

  void ProcessMonitor::collectCandidates (const std::string &dbName, ScanPass &pass)
  {
    struct dirent *de = nullptr;
    while ((de = readdir (pass.proc)) != nullptr)
      {
	if (de->d_name[0] < '1' || de->d_name[0] > '9')
	  {
	    continue;
	  }
	const pid_t pid = static_cast<pid_t> (std::atol (de->d_name));
	long long stTime = -1;
	std::string comm;
	const bool haveSt = readProcStarttime (pid, stTime, comm, pass.sawProcDenied);
	if (haveSt)
	  {
	    auto it = procCache_.find (pid);
	    if (it != procCache_.end () && it->second.starttime == stTime && it->second.comm == comm)
	      {
		it->second.seenGen = scanGen_;
		pass.sawProcDenied = pass.sawProcDenied || it->second.denied;
		pass.addCandidate (pid, it->second);
		continue;
	      }
	  }

	char buf[4096];
	char *argv[64];
	bool denied = false;
	const int argc = readCmdline (pid, buf, sizeof (buf), argv, 64, denied);
	pass.sawProcDenied = pass.sawProcDenied || denied;
	CachedProcEntry ent;
	ent.denied = denied;
	ent.starttime = stTime;
	ent.comm = comm;
	ent.seenGen = scanGen_;
	if (argc >= 2)
	  {
	    ent.isServer = std::strcmp (FormatUtil::basenameOf (argv[0]), "cub_server") == 0;
	    ent.sameName = ent.isServer && dbName == argv[1];
	    ent.utilIdx = utilityOnDb (argc, argv, dbName);
	    ent.standalone = ent.utilIdx >= 0 && isStandaloneUtility (argc, argv);
	    pass.addCandidate (pid, ent);
	  }
	/* right after exec the new name can be there before the arguments */
	if (haveSt && (argc >= 1 || comm.compare (0, 3, "cub") != 0))
	  {
	    procCache_[pid] = ent;
	  }
      }
  }

  void ProcessMonitor::dropUnseenProcesses ()
  {
    for (auto it = procCache_.begin (); it != procCache_.end ();)
      {
	it = (it->second.seenGen == scanGen_) ? std::next (it) : procCache_.erase (it);
      }
  }

  void ProcessMonitor::probeLogLock (const std::string &activeLogPath, ScanPass &pass)
  {
    ProcessSnapshot &np = pass.np;
    const int lgFd = activeLogPath.empty () ? -1 : open (activeLogPath.c_str (), O_RDONLY | O_CLOEXEC);
    if (lgFd >= 0)
      {
	struct stat lgSt{};
	if (fstat (lgFd, &lgSt) == 0)
	  {
	    pass.logSeen = true;
	    pass.files.insert (pass.files.begin (), FileId{lgSt.st_dev, lgSt.st_ino});
	  }
	struct flock fl;
	std::memset (&fl, 0, sizeof (fl));
	fl.l_type = F_WRLCK;
	fl.l_whence = SEEK_SET;
	if (fcntl (lgFd, F_GETLK, &fl) == 0)
	  {
	    /* l_pid is 0 or -1 when the holder has no pid in this namespace */
	    np.lockHolderHidden = (fl.l_type != F_UNLCK && fl.l_pid <= 0);
	    np.logLockPid = (fl.l_type == F_UNLCK) ? 0 : np.lockHolderHidden ? -1 : fl.l_pid;
	  }
	close (lgFd);
      }
  }

  void ProcessMonitor::attributeServer (ScanPass &pass)
  {
    ProcessSnapshot &np = pass.np;
    if (np.logLockPid > 0)
      {
	pass.attribute (np.logLockPid);
      }
    if (np.serverPid == 0 && !pass.files.empty () && !pass.serverCands.empty ())
      {
	if (lastFdMatchedPid_ > 0 && pass.files == lastFdFiles_ && pass.serverCands == lastFdCands_)
	  {
	    pass.attribute (lastFdMatchedPid_);
	  }
	else
	  {
	    bool sawFdDenied = false;
	    for (const auto &cand : pass.serverCands)
	      {
		const FdMatchResult mr = processHoldsAny (cand.pid, pass.files);
		if (mr == FdMatchResult::Matched)
		  {
		    pass.attribute (cand.pid);
		    break;
		  }
		/* Another database's server says nothing about this one, unless there is no log to test. */
		sawFdDenied = sawFdDenied || (mr == FdMatchResult::Denied && (cand.sameName || !pass.logSeen));
	      }
	    np.procRestricted = (np.serverPid == 0 && sawFdDenied);
	    lastFdFiles_ = pass.files;
	    lastFdCands_ = pass.serverCands;
	    lastFdMatchedPid_ = np.serverPid;
	  }
      }
    if (np.serverPid > 0)
      {
	np.lockHolderHidden = false;
      }
    else if (geteuid () != 0 && (pass.sawProcDenied || isProcHidePidRestricted ()))
      {
	np.procRestricted = true;
      }
  }

  /* A utility is ours when it works through our server, or holds our files itself (standalone mode). */
  void ProcessMonitor::selectUtility (ScanPass &pass)
  {
    ProcessSnapshot &np = pass.np;
    bool otherSameName = false;
    for (const auto &c : pass.serverCands)
      {
	otherSameName = otherSameName || (c.sameName && c.pid != np.serverPid);
      }
    const std::string srvDir = (np.serverPid > 0 && otherSameName) ? exeDir (np.serverPid) : "";
    for (const auto &u : pass.utilCands)
      {
	bool ours = (u.pid == np.logLockPid);
	if (!ours && np.serverPid > 0)
	  {
	    /* a standalone utility beside our server works on another copy, unless it holds our files */
	    ours = (srvDir.empty () || exeDir (u.pid) == srvDir)
		   && (!u.standalone || processHoldsAny (u.pid, pass.files) == FdMatchResult::Matched);
	  }
	else if (!ours && !pass.files.empty ())
	  {
	    const FdMatchResult mr = processHoldsAny (u.pid, pass.files);
	    ours = (mr == FdMatchResult::Matched);
	    np.procRestricted = np.procRestricted || mr == FdMatchResult::Denied;
	  }
	const long el = ours ? readProcessElapsed (u.pid) : 0;
	if (ours && (np.util.empty () || el > np.utilElapsed))
	  {
	    np.util = kUtilNames[u.utilIdx];
	    np.utilPid = u.pid;
	    np.utilElapsed = el;
	  }
      }
  }

  void ProcessMonitor::checkRegistration (const std::string &dbRelease, ScanPass &pass)
  {
    ProcessSnapshot &np = pass.np;
    if (np.serverPid > 0)
      {
	np.serverElapsed = readProcessElapsed (np.serverPid);
	int maj = 0, min = 0;
	const bool relKnown = (std::sscanf (dbRelease.c_str (), "%d.%d", &maj, &min) == 2);
	if (relKnown && (maj < 11 || (maj == 11 && min < 1)))
	  {
	    np.serverRegistered = -1;
	    lastRegPid_ = 0;
	    lastRegResult_ = 0;
	    regAge_ = 0;
	  }
	/* Reuse /proc/<pid>/net/unix result for 10 ticks when the same server PID is confirmed registered;
	 * always re-check every tick when unverified/not_registered so recovery completion is noticed quickly. */
	else if (np.serverPid == lastRegPid_ && pass.serverStarttime >= 0 && pass.serverStarttime == lastRegStarttime_
		 && lastRegResult_ == 1 && regAge_ < 9)
	  {
	    regAge_++;
	    np.serverRegistered = 1;
	  }
	else
	  {
	    np.serverRegistered = isServerRegistered (np.serverPid);
	    if (!relKnown && np.serverRegistered == 0)
	      {
		np.serverRegistered = -1; // may be a release that does not register this way
	      }
	    lastRegPid_ = np.serverPid;
	    lastRegStarttime_ = pass.serverStarttime;
	    lastRegResult_ = np.serverRegistered;
	    regAge_ = 0;
	  }
      }
    else
      {
	lastRegPid_ = 0;
	lastRegResult_ = 0;
	regAge_ = 0;
      }
  }

  void ProcessMonitor::scan (const std::string &dbName, const std::string &dbRelease, const std::string &activeLogPath,
			     const std::vector<FileId> &volFiles)
  {
    ScanPass pass;
    pass.np.sampledAt = std::time (nullptr);

    pass.proc = opendir ("/proc");
    if (pass.proc == nullptr || dbName.empty ())
      {
	if (pass.proc != nullptr)
	  {
	    closedir (pass.proc);
	  }
	snap_ = pass.np;
	return;
      }

    if (cachedDbName_ != dbName)
      {
	resetCaches (dbName);
      }
    scanGen_++;
    pass.np.scanned = true;
    pass.files = volFiles;
    pass.np.logLockPid = -1;
    /* before the process list, so that a server starting in between is in the list */
    probeLogLock (activeLogPath, pass);
    collectCandidates (dbName, pass);
    closedir (pass.proc);
    dropUnseenProcesses ();

    attributeServer (pass);
    selectUtility (pass);
    pass.np.lockHolderUnknown
	= pass.np.logLockPid > 0 && pass.np.serverPid == 0
	  && std::none_of (pass.utilCands.begin (), pass.utilCands.end (),
			   [&pass] (const auto &u) { return u.pid == pass.np.logLockPid; });
    checkRegistration (dbRelease, pass);
    snap_ = std::move (pass.np);
  }

  std::string ProcessMonitor::serverStateDescription (int shutdownState) const
  {
    char out[320];
    char up[32] = "";
    if (snap_.serverElapsed >= 0)
      {
	std::snprintf (up, sizeof (up), ", up %lds", snap_.serverElapsed);
      }
    if (!snap_.scanned)
      {
	std::snprintf (out, sizeof (out), "unknown (/proc not readable)");
      }
    else if (snap_.procRestricted)
      {
	std::snprintf (out, sizeof (out), "unknown (/proc hidepid or permission restricted)");
      }
    else if (snap_.lockHolderHidden)
      {
	std::snprintf (out, sizeof (out), "unknown (%s)", kHiddenHolder);
      }
    else if (snap_.lockHolderUnknown)
      {
	std::snprintf (out, sizeof (out), "unknown (%s, pid %ld)", kUnknownHolder,
		       static_cast<long> (snap_.logLockPid));
      }
    else if (snap_.serverPid > 0 && snap_.serverRegistered == 1)
      {
	std::snprintf (out, sizeof (out), "running (cub_server pid %ld%s)",
		       static_cast<long> (snap_.serverPid), up);
      }
    else if (snap_.serverPid > 0 && snap_.serverRegistered == -1)
      {
	const char *lk = (snap_.logLockPid == snap_.serverPid) ? "it holds the active log lock"
			 : (snap_.logLockPid > 0)	       ? "the active log is locked by another pid"
			 : (snap_.logLockPid == 0)	       ? "the active log is not locked"
							       : "active log lock unverified";
	std::snprintf (out, sizeof (out),
		       "running, unverified (cub_server pid %ld%s; %s; registration with cub_master is unverified)",
		       static_cast<long> (snap_.serverPid), up, lk);
      }
    else if (snap_.serverPid > 0)
      {
	std::snprintf (out, sizeof (out),
		       "not registered with cub_master (recovering, or master not running) (cub_server pid %ld%s)",
		       static_cast<long> (snap_.serverPid), up);
      }
    else if (shutdownState == 0)
      {
	std::snprintf (out, sizeof (out),
		       "no cub_server for this database on this host - the log says it did not shut down cleanly:"
		       " restart recovery has not run (or it runs elsewhere)");
      }
    else
      {
	std::snprintf (out, sizeof (out), "no cub_server for this database on this host");
      }
    return out;
  }

  std::string ProcessMonitor::serverStateDetail (int shutdownState) const
  {
    if (!snap_.scanned)
      {
	return "/proc not readable";
      }
    if (snap_.procRestricted)
      {
	return "/proc hidepid or permission restricted";
      }
    if (snap_.lockHolderHidden)
      {
	return kHiddenHolder;
      }
    if (snap_.lockHolderUnknown)
      {
	return kUnknownHolder;
      }
    if (snap_.serverPid > 0 && snap_.serverRegistered == 1)
      {
	return "";
      }
    if (snap_.serverPid > 0 && snap_.serverRegistered == -1)
      {
	return "registration with cub_master is unverified (release unknown or <11.1, or /proc/<pid>/net/unix unreadable)";
      }
    if (snap_.serverPid > 0)
      {
	return "not registered with cub_master (recovering, or master not running)";
      }
    if (shutdownState == 0)
      {
	return "not shut down cleanly: restart recovery has not run (or runs elsewhere)";
      }
    return "";
  }

  const char *ProcessMonitor::serverStateName () const noexcept
  {
    if (!snap_.scanned || snap_.procRestricted || snap_.lockHolderHidden || snap_.lockHolderUnknown)
      {
	return "unknown";
      }
    if (snap_.serverPid > 0 && snap_.serverRegistered == 1)
      {
	return "running";
      }
    if (snap_.serverPid > 0 && snap_.serverRegistered == -1)
      {
	return "running_unverified";
      }
    if (snap_.serverPid > 0)
      {
	return "not_registered";
      }
    return "not_running";
  }

  bool ProcessMonitor::holdReason (std::string &reasonOut) const
  {
    char buf[160];
    if (!snap_.util.empty ())
      {
	if (snap_.utilElapsed >= 0)
	  {
	    const long m = snap_.utilElapsed / 60;
	    const long s = snap_.utilElapsed % 60;
	    std::snprintf (buf, sizeof (buf), "%s running (pid %ld, %ldm%02lds)",
			   snap_.util.c_str (), static_cast<long> (snap_.utilPid), m, s);
	  }
	else
	  {
	    std::snprintf (buf, sizeof (buf), "%s running (pid %ld)",
			   snap_.util.c_str (), static_cast<long> (snap_.utilPid));
	  }
	reasonOut = buf;
	return true;
      }
    if (snap_.serverPid > 0 && snap_.serverRegistered == 0)
      {
	if (snap_.serverElapsed >= 0)
	  {
	    std::snprintf (buf, sizeof (buf),
			   "cub_server not registered with cub_master (recovering, or master not running) (pid %ld, %lds)",
			   static_cast<long> (snap_.serverPid), snap_.serverElapsed);
	  }
	else
	  {
	    std::snprintf (buf, sizeof (buf),
			   "cub_server not registered with cub_master (recovering, or master not running) (pid %ld)",
			   static_cast<long> (snap_.serverPid));
	  }
	reasonOut = buf;
	return true;
      }
    reasonOut.clear ();
    return false;
  }
} // namespace cub_volmap
