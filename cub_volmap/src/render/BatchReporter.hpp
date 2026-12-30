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

#ifndef CUB_VOLMAP_RENDER_BATCH_REPORTER_HPP_
#define CUB_VOLMAP_RENDER_BATCH_REPORTER_HPP_

#include "core/Options.hpp"
#include "monitor/DiskIoMonitor.hpp"
#include "monitor/ProcessMonitor.hpp"
#include "render/Reporter.hpp"
#include "storage/BufferPoolSnapshot.hpp"
#include "storage/FileDiscovery.hpp"
#include "storage/FileRegistry.hpp"
#include "storage/RecordInspector.hpp"
#include "storage/VolumeRepository.hpp"

#include <string>
#include <vector>

namespace cub_volmap
{
  /* What the batch tables show for one volume. */
  struct VolumeStat
  {
    Volume *vol = nullptr;
    bool trusted = true;		/* the sector table could be read */
    long meta = 0;			/* volume header and sector table */
    long unreserved = 0;
    long unknown = 0;			/* reserved, no owner found */
    long unverified = 0;
    int64_t allocPages = 0;

    int64_t sectorBytes () const
    {
	return static_cast<int64_t> (kSectNPages) * vol->ioPageSize ();
    }
    int64_t allocBytes () const
    {
	return allocPages * vol->ioPageSize ();
    }
    int64_t sizeBytes () const
    {
	return static_cast<int64_t> (vol->totalPages ()) * vol->ioPageSize ();
    }
  };

  struct KindStat
  {
    const char *name;
    char letter;
    const char *tone1;
    const char *tone2;
    int files = 0;
    int64_t reserved = 0;
    int64_t used = 0;

    KindStat (const char *n, char l, const char *t1, const char *t2) : name (n), letter (l), tone1 (t1), tone2 (t2) {}
  };

  /* Renders human-readable volume maps (coloured on a terminal), per-kind sums,
   * skipped volumes, and optional --check/--warn-idle findings. */
  class BatchReporter : public Reporter
  {
    public:
      BatchReporter (const Options &opts, VolumeRepository &vols, FileRegistry &files,
		     const FileDiscovery &discovery, const BufferPoolSnapshot &bufmap,
		     const ProcessMonitor &proc, DiskIoMonitor &io, RecordInspector &inspector);

      DiagnosticReport emit (FILE *out) override;

    private:
      void printShutdown (FILE *fp) const;
      void printEnvironment (FILE *fp) const;
      void printDiscovery (FILE *fp) const;
      void printSkipped (FILE *fp) const;
      struct MapRow
      {
	std::string text;
	std::string kinds;
	int cells = 0;
      };

      std::vector<std::string> volumeNotes (const VolumeStat &st, bool sameFmt) const;
      std::vector<KindStat> kindStats (const std::vector<VolumeStat> &stats) const;
      std::vector<MapRow> mapRows (const VolumeStat &st, long perPages, int width);
      long cellPages (const std::vector<VolumeStat> &stats, long from, int width) const;
      std::string cellSize (const std::vector<VolumeStat> &stats, long perPages) const;
      void printShadeLegend (FILE *fp) const;
      int printMaps (FILE *fp, const std::vector<VolumeStat> &stats, bool sameFmt);
      struct LaneLayout;
      struct VolumeLanes;
      LaneLayout laneLayout (const std::vector<VolumeStat> &stats) const;
      VolumeLanes buildLanes (const VolumeStat &st, const LaneLayout &lay);
      std::string laneName (int l, bool first, const LaneLayout &lay) const;
      std::vector<std::string> laneRows (const VolumeStat &st, const LaneLayout &lay, const VolumeLanes &v) const;
      int printLanes (FILE *fp, const std::vector<VolumeStat> &stats, bool sameFmt);
      struct KindTable;
      KindTable collectKinds (const std::vector<VolumeStat> &stats) const;
      void printKindTable (FILE *fp, const std::vector<VolumeStat> &stats, int tableWidth) const;
      void printFindings (FILE *fp, const DiagnosticReport &report) const;

      const Options &opts_;
      VolumeRepository &vols_;
      FileRegistry &files_;
      const FileDiscovery &discovery_;
      const BufferPoolSnapshot &bufmap_;
      const ProcessMonitor &proc_;
      DiskIoMonitor &io_;
      RecordInspector &inspector_;
  };
} // namespace cub_volmap

#endif // CUB_VOLMAP_RENDER_BATCH_REPORTER_HPP_
