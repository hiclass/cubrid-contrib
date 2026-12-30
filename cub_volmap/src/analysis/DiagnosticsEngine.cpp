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

#include "analysis/DiagnosticsEngine.hpp"
#include "analysis/FragmentationAnalyzer.hpp"
#include "core/FormatUtil.hpp"
#include "monitor/DiskIoMonitor.hpp"

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>

namespace cub_volmap
{
  namespace
  {
    __attribute__ ((format (printf, 1, 2)))
    std::string formatDynamic (const char *fmt, ...)
    {
      va_list ap1;
      va_start (ap1, fmt);
      va_list ap2;
      va_copy (ap2, ap1);
      const int needed = std::vsnprintf (nullptr, 0, fmt, ap1);
      va_end (ap1);
      if (needed < 0)
	{
	  va_end (ap2);
	  return {};
	}
      std::string out (static_cast<size_t> (needed), '\0');
      std::vsnprintf (&out[0], static_cast<size_t> (needed) + 1, fmt, ap2);
      va_end (ap2);
      return out;
    }

    /* Out-of-range volume version note (never a corruption finding). */
    void noteUnsupportedVersion (DiagnosticReport &report, const Options &opts, VolumeRepository &vols)
    {
      std::string unsupportedDet;
      std::string unsupportedSpec;
      if (vols.unsupportedInfoSelected (opts.volFilter, unsupportedDet, unsupportedSpec))
	{
	  const std::string msg = VolumeLayoutDetector::unsupportedBanner (unsupportedDet, unsupportedSpec);
	  std::string j = formatDynamic (
	      "{\"note\": \"unsupported_volume_version\", \"detected_version\": \"%s\", \"applied_spec\": \"%s\","
	      " \"message\": \"%s\"}",
	      FormatUtil::jsonEscape (unsupportedDet).c_str (), FormatUtil::jsonEscape (unsupportedSpec).c_str (),
	      FormatUtil::jsonEscape (msg).c_str ());
	  report.notes.push_back (DiagnosticItem{"unsupported_volume_version", std::move (j), msg});
	}
    }

    /* Skipped volumes with damaged or unrecognized headers. */
    void reportSkippedVolumes (DiagnosticReport &report, const Options &opts, VolumeRepository &vols)
    {
      for (const auto &sk : vols.skipped ())
	{
	  if (!opts.volFilter.isSelected (sk.listedVolId))
	    {
	      continue;
	    }
	  const std::string ep = FormatUtil::jsonEscape (sk.path);
	  const std::string er = FormatUtil::jsonEscape (sk.reason);
	  if (sk.cause == SkipCause::Damaged)
	    {
	      std::string j = formatDynamic (
		  "{\"finding\": \"volume_header_damaged\", \"listed_volid\": %d, \"path\": \"%s\", \"reason\": \"%s\"}",
		  sk.listedVolId, ep.c_str (), er.c_str ());
	      std::string h = formatDynamic (
		  "[vol %d] %s: %s - volume not shown, its header is not a valid volume header",
		  sk.listedVolId, sk.path.c_str (), sk.reason.c_str ());
	      report.findings.push_back (DiagnosticItem{"volume_header_damaged", std::move (j), std::move (h)});
	    }
	  else if (sk.cause == SkipCause::Unrecognized)
	    {
	      std::string j = formatDynamic (
		  "{\"finding\": \"volume_header_unrecognized\", \"listed_volid\": %d, \"path\": \"%s\", \"reason\": \"%s\"}",
		  sk.listedVolId, ep.c_str (), er.c_str ());
	      std::string h = formatDynamic (
		  "[vol %d] %s: %s - volume not shown, a CUBRID volume header volmap cannot read",
		  sk.listedVolId, sk.path.c_str (), sk.reason.c_str ());
	      report.findings.push_back (DiagnosticItem{"volume_header_unrecognized", std::move (j), std::move (h)});
	    }
	}
    }

    void noteMixedFormats (DiagnosticReport &report, const Options &opts, VolumeRepository &vols)
    {
      bool seenFmt = false;
      INT32 firstFmt = 0;
      bool mixedFmt = false;
      for (int vi = 0; vi < vols.count (); vi++)
	{
	  const Volume &vchk = vols.at (vi);
	  if (!opts.volFilter.isSelected (vchk.volId ()))
	    {
	      continue;
	    }
	  if (!seenFmt)
	    {
	      seenFmt = true;
	      firstFmt = vchk.storageFormat ();
	    }
	  else if (vchk.storageFormat () != firstFmt)
	    {
	      mixedFmt = true;
	    }
	}
      if (mixedFmt)
	{
	  std::string j = "{\"note\": \"storage_format_mixed\"}";
	  std::string h = "selected volumes have mixed storage_format values";
	  report.notes.push_back (DiagnosticItem{"storage_format_mixed", std::move (j), std::move (h)});
	}
    }

    void noteTdePages (DiagnosticReport &report, const Volume &vol)
    {
      if (vol.tdePages () > 0)
	{
	  std::string j = formatDynamic ("{\"note\": \"tde_encrypted_pages\", \"volid\": %d, \"sampled\": %ld}",
					 static_cast<int> (vol.volId ()), vol.tdePages ());
	  std::string h = formatDynamic (
	      "[vol %d] TDE-encrypted pages (%ld sampled) - contents not interpretable without the key; not a finding",
	      static_cast<int> (vol.volId ()), vol.tdePages ());
	  report.notes.push_back (DiagnosticItem{"tde_encrypted_pages", std::move (j), std::move (h)});
	}
    }

    void noteUnsupportedFormat (DiagnosticReport &report, const Volume &vol)
    {
      std::string msg = formatDynamic (
	  "unsupported storage format %d - shown using format %d layout, values may be wrong",
	  static_cast<int> (vol.storageFormat ()), kMaxSupportedStorageFormat);
      std::string j = formatDynamic (
	  "{\"note\": \"storage_format_unsupported\", \"volid\": %d, \"storage_format\": %d,"
	  " \"read_as\": %d, \"message\": \"%s\"}",
	  static_cast<int> (vol.volId ()), static_cast<int> (vol.storageFormat ()),
	  kMaxSupportedStorageFormat, FormatUtil::jsonEscape (msg).c_str ());
      std::string h = formatDynamic ("[vol %d] %s", static_cast<int> (vol.volId ()), msg.c_str ());
      report.notes.push_back (DiagnosticItem{"storage_format_unsupported", std::move (j), std::move (h)});
    }

    struct SectorCounts
    {
      long unknown = 0, firstUnknown = -1;
      long reserved = 0;
      int64_t allocated = 0;		/* pages */
      long switches = 0;			/* neighbouring sectors of different files */
    };

    SectorCounts countSectors (const Volume &vol)
    {
      const auto &r = vol.read ();
      SectorCounts sc;

      for (DKNSECTS s = 0; s < vol.nSectTotal (); s++)
	{
	  const size_t idx = static_cast<size_t> (s);
	  sc.reserved += r.stab[idx];
	  sc.allocated += r.alloc[idx];
	  if (r.stab[idx] && r.owner[idx] < 0 && !vol.isSystemSector (s))
	    {
	      if (sc.firstUnknown < 0)
		{
		  sc.firstUnknown = s;
		}
	      sc.unknown++;
	    }
	  if (s > 0 && r.owner[idx] >= 0 && r.owner[idx - 1] >= 0 && r.owner[idx] != r.owner[idx - 1])
	    {
	      sc.switches++;
	    }
	}
      return sc;
    }

    void reportUnknownOwners (DiagnosticReport &report, const Volume &vol, const SectorCounts &sc, long sweepLeft)
    {
      if (sc.unknown > 0)
	{
	  if (sweepLeft > 0)
	    {
	      std::string j = formatDynamic (
		  "{\"note\": \"sweep_skipped\", \"volid\": %d, \"count\": %ld, \"first_sectid\": %ld}",
		  static_cast<int> (vol.volId ()), sc.unknown, sc.firstUnknown);
	      std::string h = formatDynamic (
		  "[vol %d] %ld reserved sectors with no known owner were not examined (first sectid %ld)"
		  " - rerun with --full-sweep to examine them",
		  static_cast<int> (vol.volId ()), sc.unknown, sc.firstUnknown);
	      report.notes.push_back (DiagnosticItem{"sweep_skipped", std::move (j), std::move (h)});
	    }
	  else
	    {
	      std::string j = formatDynamic (
		  "{\"finding\": \"unknown_owner_sectors\", \"volid\": %d, \"count\": %ld, \"first_sectid\": %ld}",
		  static_cast<int> (vol.volId ()), sc.unknown, sc.firstUnknown);
	      std::string h = formatDynamic (
		  "[vol %d] reserved sectors with no owning file: %ld (first sectid %ld) - in use, but no file claims them",
		  static_cast<int> (vol.volId ()), sc.unknown, sc.firstUnknown);
	      report.findings.push_back (DiagnosticItem{"unknown_owner_sectors", std::move (j), std::move (h)});
	    }
	}
    }

    void reportIdleSpace (DiagnosticReport &report, const Options &opts, const Volume &vol, const SectorCounts &sc)
    {
      /* Temporary-purpose volumes are not compaction/reclamation targets and are excluded from --warn-idle. */
      if (opts.warnIdlePct > 0 && sc.reserved > 0 && !vol.isTempPurpose ())
	{
	  const double ip = 100.0 * (1.0 - static_cast<double> (sc.allocated) / (static_cast<double> (sc.reserved) * kSectNPages));
	  if (ip >= static_cast<double> (opts.warnIdlePct))
	    {
	      std::string j = formatDynamic (
		  "{\"finding\": \"idle_over_threshold\", \"volid\": %d, \"idle_pct\": %.2f, \"threshold\": %d}",
		  static_cast<int> (vol.volId ()), ip, opts.warnIdlePct);
	      std::string h = formatDynamic (
		  "[vol %d] idle space %.2f%% exceeds --warn-idle=%d - reserved-but-unused space worth reclaiming",
		  static_cast<int> (vol.volId ()), ip, opts.warnIdlePct);
	      report.findings.push_back (DiagnosticItem{"idle_over_threshold", std::move (j), std::move (h)});
	      report.hasIdleOverThreshold = true;
	    }
	}
    }

    void noteDeepScan (DiagnosticReport &report, const Volume &vol)
    {
      /* --deep counters: notes only (a live server may show not-yet-written pages as id mismatches). */
      if (vol.deep ().idMismatch > 0)
	{
	  std::string j = formatDynamic ("{\"note\": \"deep_page_id_mismatch\", \"volid\": %d, \"pages\": %lld}",
					 static_cast<int> (vol.volId ()), static_cast<long long> (vol.deep ().idMismatch));
	  std::string h = formatDynamic ("[vol %d] --deep: %lld allocated pages whose header id differs from their "
					 "position were skipped (not yet written on a live DB, or damaged); not a finding",
					 static_cast<int> (vol.volId ()), static_cast<long long> (vol.deep ().idMismatch));
	  report.notes.push_back (DiagnosticItem{"deep_page_id_mismatch", std::move (j), std::move (h)});
	}
      if (vol.deep ().readFailSects > 0)
	{
	  std::string j = formatDynamic ("{\"note\": \"deep_sector_read_failed\", \"volid\": %d, \"sectors\": %lld}",
					 static_cast<int> (vol.volId ()), static_cast<long long> (vol.deep ().readFailSects));
	  std::string h = formatDynamic ("[vol %d] --deep: %lld reserved sectors could not be read fully and were "
					 "skipped (file truncated or I/O error); not a finding",
					 static_cast<int> (vol.volId ()), static_cast<long long> (vol.deep ().readFailSects));
	  report.notes.push_back (DiagnosticItem{"deep_sector_read_failed", std::move (j), std::move (h)});
	}
    }

    void reportFragmentation (DiagnosticReport &report, const Volume &vol, const SectorCounts &sc, FileRegistry &files,
			      RecordInspector &inspector)
    {
      if (!vol.isTempPurpose () && sc.reserved >= 1000 && static_cast<int64_t> (sc.switches) * 100 > static_cast<int64_t> (sc.reserved) * 2)
	{
	  const double pct = 100.0 * static_cast<double> (sc.switches) / static_cast<double> (sc.reserved);
	  const int rot = DiskIoMonitor::mediaRotational (vol.path ().c_str ());
	  const char *mnote = DiskIoMonitor::mediaNote (rot);
	  std::string j = formatDynamic (
	      "{\"finding\": \"fragmentation\", \"volid\": %d, \"pct\": %.2f,"
	      " \"owner_switches\": %ld, \"sectors_reserved\": %ld,"
	      " \"media_rotational\": %d, \"media_note\": \"%s\"}",
	      static_cast<int> (vol.volId ()), pct, sc.switches, sc.reserved, rot, mnote);
	  std::string h = formatDynamic (
	      "[vol %d] fragmentation %.2f%% (%ld owner switches / %ld reserved sectors)"
	      " - see compaction_priority for which objects are interleaved [rotational=%d: %s]",
	      static_cast<int> (vol.volId ()), pct, sc.switches, sc.reserved, rot, mnote);
	  report.findings.push_back (DiagnosticItem{"fragmentation", std::move (j), std::move (h)});

	  const auto frags = FragmentationAnalyzer::analyzeVolume (vol, files);
	  int emitted = 0;
	  for (size_t t = 0; t < frags.size () && emitted < 2; t++)
	    {
	      if (frags[t].extents <= 1)
		{
		  break;
		}
	      if (frags[t].peerIdx < 0)
		{
		  continue;
		}
	      emitted++;
	      const std::string lab = inspector.fileLabel (frags[t].fileIdx);
	      const std::string plab = inspector.fileLabel (frags[t].peerIdx);
	      const std::string elab = FormatUtil::jsonEscape (lab);
	      const std::string eplab = FormatUtil::jsonEscape (plab);
	      std::string jf = formatDynamic (
		  "{\"finding\": \"fragmented_object\", \"volid\": %d, \"object\": \"%s\","
		  " \"sectors\": %ld, \"extents\": %ld, \"interleaved_with\": \"%s\", \"boundaries\": %ld}",
		  static_cast<int> (vol.volId ()), elab.c_str (), frags[t].sectors, frags[t].extents,
		  eplab.c_str (), frags[t].peerBoundaries);
	      std::string hf = formatDynamic (
		  "[vol %d] '%s' occupies %ld sectors in %ld extents, interleaved with '%s' at %ld boundaries [%s]",
		  static_cast<int> (vol.volId ()), lab.c_str (), frags[t].sectors, frags[t].extents,
		  plab.c_str (), frags[t].peerBoundaries, mnote);
	      report.findings.push_back (DiagnosticItem{"fragmented_object", std::move (jf), std::move (hf)});
	    }
	}
    }

    void reportBufmapMismatch (DiagnosticReport &report, const Volume &vol, const SectorCounts &sc, const BufferPoolSnapshot &bufmap,
			       long sweepLeft)
    {
      if (bufmap.isLoaded () && vol.bufmap ().available () && !vol.isTempPurpose ()
	  && !(sweepLeft > 0 && sc.unknown > 0))
	{
	  const auto &bm = vol.bufmap ();
	  const long npv = vol.totalPages ();
	  long unalloc = 0, first = -1;
	  for (long p = 0; p < npv; p++)
	    {
	      if (bm.bufpg[static_cast<size_t> (p)] != 0 && p > static_cast<long> (vol.sysLastPage ())
		  && !vol.isPageAllocated (p))
		{
		  if (first < 0)
		    {
		      first = p;
		    }
		  unalloc++;
		}
	    }
	  if (unalloc > 0 && bm.total >= 64 && static_cast<int64_t> (unalloc) * 10 > static_cast<int64_t> (bm.total) * 9)
	    {
	      std::string j = formatDynamic (
		  "{\"finding\": \"bufmap_snapshot_mismatch\", \"volid\": %d, \"unallocated\": %ld, \"buffered\": %ld, \"first_pageid\": %ld}",
		  static_cast<int> (vol.volId ()), unalloc, bm.total, first);
	      std::string h = formatDynamic (
		  "[vol %d] %ld of %ld buffered pages are not allocated on disk (first page %ld) - stale or mismatched --bufmap snapshot",
		  static_cast<int> (vol.volId ()), unalloc, bm.total, first);
	      report.findings.push_back (DiagnosticItem{"bufmap_snapshot_mismatch", std::move (j), std::move (h)});
	    }
	}
    }

    void reportCorruptPages (DiagnosticReport &report, const Volume &vol)
    {
      if (vol.deep ().corruptPages > 0)
	{
	  std::string j = formatDynamic ("{\"finding\": \"corrupt_slotted_page\", \"volid\": %d, \"count\": %lld}",
					 static_cast<int> (vol.volId ()),
					 static_cast<long long> (vol.deep ().corruptPages));
	  std::string h = formatDynamic (
	      "[vol %d] %lld allocated slotted pages failed SPAGE_HEADER self-check (--deep)",
	      static_cast<int> (vol.volId ()), static_cast<long long> (vol.deep ().corruptPages));
	  report.findings.push_back (DiagnosticItem{"corrupt_slotted_page", std::move (j), std::move (h)});
	}
    }

    void reportDuplicateOwners (DiagnosticReport &report, VolumeRepository &vols, long dupSectorClaims, int firstDupVol,
				long firstDupSect)
    {
      /* A claim can come from any volume, so one unknown storage format makes the count unreliable. */
      bool unknownFormat = false;
      for (int vi = 0; vi < vols.count (); vi++)
	{
	  unknownFormat = unknownFormat || vols.at (vi).isUnsupportedStorageFormat ();
	}
      if (dupSectorClaims > 0 && !unknownFormat)
	{
	  std::string j = formatDynamic (
	      "{\"finding\": \"duplicate_sector_owner\", \"count\": %ld, \"first_volid\": %d, \"first_sectid\": %ld}",
	      dupSectorClaims, firstDupVol, firstDupSect);
	  std::string h = formatDynamic (
	      "[discovery] %ld sector ownership conflict(s) (first vol %d sect %ld) - two files claim the same sector",
	      dupSectorClaims, firstDupVol, firstDupSect);
	  report.findings.push_back (DiagnosticItem{"duplicate_sector_owner", std::move (j), std::move (h)});
	}
    }

    /* A claim counts only when the file still owns sectors and both volumes involved can be read. */
    bool isReliableClaim (const UnreservedSectorClaim &u, const Options &opts, VolumeRepository &vols, FileRegistry &files)
    {
      if (u.fileIdx < 0 || u.fileIdx >= files.count ())
	{
	  return false;
	}
      const FileEntry &fe = files[u.fileIdx];
      /* Exclude files with no remaining matched sectors to avoid duplicating stale_file_entry. */
      if (fe.isTombstone () || fe.sectorsSeen == 0 || fe.vfid.volid != u.vfid.volid
	  || fe.vfid.fileid != u.vfid.fileid)
	{
	  return false;
	}
      if (!opts.volFilter.isSelected (u.volid))
	{
	  return false;
	}
      const Volume *sv = vols.findByVolId (u.volid);
      if (sv == nullptr || sv->stabOutOfRange () || sv->isUnsupportedVersion ()
	  || sv->isUnsupportedStorageFormat ())
	{
	  return false;
	}
      /* The claim itself comes from the file header, so its volume must be readable too. */
      const Volume *hv = vols.findByVolId (fe.vfid.volid);
      if (hv == nullptr || hv->isUnsupportedVersion () || hv->isUnsupportedStorageFormat ())
	{
	  return false;
	}
      return true;
    }

    void reportUnreservedSectors (DiagnosticReport &report, const Options &opts, VolumeRepository &vols, FileRegistry &files,
				  const std::vector<UnreservedSectorClaim> *unreservedSects)
    {
      if (unreservedSects != nullptr && !unreservedSects->empty ())
	{
	  long unresCount = 0;
	  int firstVol = -1;
	  DKNSECTS firstSect = -1;
	  INT16 firstFv = -1;
	  INT32 firstFf = -1;
	  for (const auto &u : *unreservedSects)
	    {
	      if (!isReliableClaim (u, opts, vols, files))
		{
		  continue;
		}
	      const FileEntry &fe = files[u.fileIdx];
	      if (unresCount == 0)
		{
		  firstVol = static_cast<int> (u.volid);
		  firstSect = u.sectid;
		  firstFv = fe.vfid.volid;
		  firstFf = fe.vfid.fileid;
		}
	      unresCount++;
	    }
	  if (unresCount > 0)
	    {
	      std::string j = formatDynamic (
		  "{\"finding\": \"file_sector_not_reserved\", \"count\": %ld, \"first_volid\": %d,"
		  " \"first_sectid\": %ld, \"first_vfid\": \"%d|%d\"}",
		  unresCount, firstVol, static_cast<long> (firstSect),
		  static_cast<int> (firstFv), static_cast<int> (firstFf));
	      std::string h = formatDynamic (
		  "file-owned sectors not reserved in the sector table: %ld (first vol %d sect %ld, file %d|%d)"
		  " - a file header claims a sector the sector table shows free;"
		  " on a running DB rerun after a checkpoint (the two can lag)",
		  unresCount, firstVol, static_cast<long> (firstSect),
		  static_cast<int> (firstFv), static_cast<int> (firstFf));
	      report.findings.push_back (DiagnosticItem{"file_sector_not_reserved", std::move (j), std::move (h)});
	    }
	}
    }

    void reportFileLimit (DiagnosticReport &report, FileRegistry &files)
    {
      if (files.overflowed ())
	{
	  std::string j = formatDynamic ("{\"finding\": \"file_limit_exceeded\", \"limit\": %d}", kMaxFiles);
	  std::string h = formatDynamic (
	      "[discovery] database exceeds %d files - remaining files omitted and their sectors appear unowned",
	      kMaxFiles);
	  report.findings.push_back (DiagnosticItem{"file_limit_exceeded", std::move (j), std::move (h)});
	}
    }

    void reportStaleFiles (DiagnosticReport &report, const Options &opts, VolumeRepository &vols, FileRegistry &files)
    {
      for (int fi = 0; fi < files.count (); fi++)
	{
	  const FileEntry &f = files[fi];
	  const Volume *hv = vols.findByVolId (f.vfid.volid);
	  if (f.sectorsSeen == 0 && f.nSectorTotal > 0 && opts.volFilter.isSelected (f.vfid.volid)
	      && (hv == nullptr || !hv->isUnsupportedStorageFormat ()))
	    {
	      std::string j = formatDynamic ("{\"finding\": \"stale_file_entry\", \"vfid\": \"%d|%d\"}",
					     static_cast<int> (f.vfid.volid), static_cast<int> (f.vfid.fileid));
	      std::string h = formatDynamic (
		  "[file %d|%d] file header found, but it owns no sector now - dropped or reused during the scan, or damaged",
		  static_cast<int> (f.vfid.volid), static_cast<int> (f.vfid.fileid));
	      report.findings.push_back (DiagnosticItem{"stale_file_entry", std::move (j), std::move (h)});
	    }
	}
    }
  } // namespace

  bool DiagnosticReport::shouldExit2 (const Options &opts) const noexcept
  {
    if (opts.check)
      {
	return !findings.empty ();
      }
    if (opts.warnIdlePct > 0)
      {
	return hasIdleOverThreshold;
      }
    return false;
  }

  void DiagnosticsEngine::noteRunningServer (DiagnosticReport &report, const char *serverState)
  {
    if (std::strcmp (serverState, "not_running") == 0)
      {
	return;
      }
    std::string kinds, list;
    for (const char *kind : {"unknown_owner_sectors", "file_sector_not_reserved", "stale_file_entry",
			     "duplicate_sector_owner"})
      {
	for (const auto &f : report.findings)
	  {
	    if (f.kind == kind)
	      {
		kinds += (kinds.empty () ? "\"" : ", \"") + f.kind + "\"";
		list += (list.empty () ? "" : ", ") + f.kind;
		break;
	      }
	  }
      }
    if (kinds.empty ())
      {
	return;
      }
    const bool unknown = std::strcmp (serverState, "unknown") == 0;
    report.notes.push_back (DiagnosticItem{
	"findings_while_server_running",
	std::string ("{\"note\": \"findings_while_server_running\", \"server_state\": \"") + serverState
	    + "\", \"findings\": [" + kinds + "]}",
	list + (unknown ? ": the server may be running" : ": the server is running")
	    + ", so these can come from pages not written yet - stop the server and check again"});
  }

  DiagnosticReport DiagnosticsEngine::evaluate (const Options &opts, VolumeRepository &vols, FileRegistry &files,
						const BufferPoolSnapshot &bufmap, RecordInspector &inspector,
						long sweepLeft, long dupSectorClaims, int firstDupVol,
						long firstDupSect,
						const std::vector<UnreservedSectorClaim> *unreservedSects)
  {
    DiagnosticReport report;
    noteUnsupportedVersion (report, opts, vols);
    reportSkippedVolumes (report, opts, vols);
    noteMixedFormats (report, opts, vols);

    for (int vi = 0; vi < vols.count (); vi++)
      {
	Volume &vol = vols.at (vi);
	if (!opts.volFilter.isSelected (vol.volId ()))
	  {
	    continue;
	  }
	/* Skip integrity findings on out-of-range volume versions (notes[] only, exit 3). */
	if (vol.isUnsupportedVersion ())
	  {
	    noteTdePages (report, vol);
	    continue;
	  }
	/* Skip integrity findings on unsupported newer storage formats (notes[] only, exit 3). */
	if (vol.isUnsupportedStorageFormat ())
	  {
	    noteUnsupportedFormat (report, vol);
	    continue;
	  }
	const SectorCounts sc = countSectors (vol);
	reportUnknownOwners (report, vol, sc, sweepLeft);
	reportIdleSpace (report, opts, vol, sc);
	noteTdePages (report, vol);
	noteDeepScan (report, vol);
	reportFragmentation (report, vol, sc, files, inspector);
	reportBufmapMismatch (report, vol, sc, bufmap, sweepLeft);
	reportCorruptPages (report, vol);
      }

    /* Global discovery anomalies (skipped on out-of-range volume versions). */
    if (!vols.hasUnsupportedVersion ())
      {
	reportDuplicateOwners (report, vols, dupSectorClaims, firstDupVol, firstDupSect);
	reportUnreservedSectors (report, opts, vols, files, unreservedSects);
	reportFileLimit (report, files);
	reportStaleFiles (report, opts, vols, files);
      }

    return report;
  }
} // namespace cub_volmap
