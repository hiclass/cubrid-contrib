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

#ifndef CUB_VOLMAP_MONITOR_PROCESS_MONITOR_HPP_
#define CUB_VOLMAP_MONITOR_PROCESS_MONITOR_HPP_

#include <cstdint>
#include <ctime>
#include <string>
#include <sys/types.h>
#include <unordered_map>
#include <vector>

namespace cub_volmap
{
  /* A file by device and inode: what a process is matched against, never a name or a path. */
  struct FileId
  {
    dev_t dev = 0;
    ino_t ino = 0;

    bool operator== (const FileId &o) const noexcept { return dev == o.dev && ino == o.ino; }
  };

  struct ProcessSnapshot
  {
    bool scanned = false;
    bool procRestricted = false;
    bool lockHolderHidden = false; // the active log is locked by a process of another pid namespace
    bool lockHolderUnknown = false; // ... by logLockPid, neither our server nor a known utility
    pid_t serverPid = 0;
    int serverRegistered = 0; // 1 registered, 0 not, -1 not observable (<11.1)
    pid_t logLockPid = -1;    // holder of active log write lock, 0 nobody, -1 unchecked or not identifiable
    long serverElapsed = 0;
    std::string util;
    pid_t utilPid = 0;
    long utilElapsed = 0;
    time_t sampledAt = 0;
  };

  /* Reads /proc/<pid>/cmdline, /proc/<pid>/stat, /proc/<pid>/status, /proc/<pid>/net/unix,
   * and active log fcntl F_GETLK without ever contacting cub_server. Caches per-(pid, starttime)
   * cmdline classifications to avoid repeatedly touching target mm->mmap_lock across ticks. */
  class ProcessMonitor
  {
    public:
      /* A server is ours when it holds the lock on activeLogPath, or has that file or one of volFiles
       * open. dbName only tells whose unreadable /proc entries leave the answer open. */
      void scan (const std::string &dbName, const std::string &dbRelease, const std::string &activeLogPath,
		 const std::vector<FileId> &volFiles);

      const ProcessSnapshot &snapshot () const noexcept { return snap_; }

      std::string serverStateDescription (int shutdownState) const;
      std::string serverStateDetail (int shutdownState) const;
      const char *serverStateName () const noexcept;
      bool holdReason (std::string &reasonOut) const;

    private:
      struct CachedProcEntry
      {
	long long starttime = -1;
	std::string comm; // changes at exec, the start time does not
	bool isServer = false;
	bool sameName = false;
	int utilIdx = -1;
	bool standalone = false;
	bool denied = false; // the arguments could not be read
	uint64_t seenGen = 0;
      };

      struct CandKey
      {
	pid_t pid = 0;
	long long starttime = -1;
	bool sameName = false;

	bool operator== (const CandKey &o) const noexcept { return pid == o.pid && starttime == o.starttime; }
      };

      static int readCmdline (pid_t pid, char *buf, size_t bufsz, char **argv, int maxargv, bool &deniedOut);
      static bool readProcStarttime (pid_t pid, long long &startOut, std::string &commOut, bool &deniedOut);
      static long readProcessElapsed (pid_t pid);
      static int isServerRegistered (pid_t pid);

      /* Steps of scan (), in this order. */
      struct ScanPass;
      void resetCaches (const std::string &dbName);
      void collectCandidates (const std::string &dbName, ScanPass &pass);
      void dropUnseenProcesses ();
      static void probeLogLock (const std::string &activeLogPath, ScanPass &pass);
      void attributeServer (ScanPass &pass);
      static void selectUtility (ScanPass &pass);
      void checkRegistration (const std::string &dbRelease, ScanPass &pass);

      ProcessSnapshot snap_;
      std::string cachedDbName_;
      uint64_t scanGen_ = 0;
      std::unordered_map<pid_t, CachedProcEntry> procCache_;

      pid_t lastRegPid_ = 0;
      long long lastRegStarttime_ = -1;
      int lastRegResult_ = 0;
      unsigned regAge_ = 0;

      std::vector<FileId> lastFdFiles_;
      std::vector<CandKey> lastFdCands_;
      pid_t lastFdMatchedPid_ = 0;
  };
} // namespace cub_volmap

#endif // CUB_VOLMAP_MONITOR_PROCESS_MONITOR_HPP_
