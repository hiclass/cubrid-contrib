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

#include "storage/FileDiscovery.hpp"
#include "core/FormatUtil.hpp"

#include <algorithm>
#include <numeric>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/vfs.h>
#include <unistd.h>
#include <unordered_set>

namespace cub_volmap
{
  namespace
  {
    size_t osPageSz () noexcept
    {
      const long p = sysconf (_SC_PAGESIZE);
      return (p > 0) ? static_cast<size_t> (p) : 4096;
    }

    struct ColdRangeSnap
    {
      size_t alignedOff = 0;
      std::vector<unsigned char> vec;
    };

    bool snapshotColdPages (int fd, off_t off, size_t len, ColdRangeSnap &out)
    {
      out.alignedOff = 0;
      out.vec.clear ();
      if (fd < 0 || off < 0 || len == 0)
	{
	  return false;
	}
      const size_t osPg = osPageSz ();
      const size_t start = static_cast<size_t> (off);
      const size_t alignedOff = (start / osPg) * osPg;
      const size_t alignedEnd = ((start + len + osPg - 1) / osPg) * osPg;
      const size_t alignedLen = (alignedEnd > alignedOff) ? (alignedEnd - alignedOff) : osPg;
      void *ptr = mmap (nullptr, alignedLen, PROT_READ, MAP_SHARED, fd, static_cast<off_t> (alignedOff));
      if (ptr == MAP_FAILED)
	{
	  return false;
	}
      const size_t nOsPg = alignedLen / osPg;
      out.vec.resize (nOsPg);
      const bool ok = (mincore (ptr, alignedLen, out.vec.data ()) == 0);
      munmap (ptr, alignedLen);
      if (!ok)
	{
	  out.vec.clear ();
	  return false;
	}
      out.alignedOff = alignedOff;
      return true;
    }

    void returnColdPages (int fd, const ColdRangeSnap &snap)
    {
      if (fd < 0 || snap.vec.empty ())
	{
	  return;
	}
      const size_t osPg = osPageSz ();
      const size_t n = snap.vec.size ();
      size_t r0 = static_cast<size_t> (-1);
      for (size_t i = 0; i <= n; i++)
	{
	  const bool cold = (i < n) && ((snap.vec[i] & 1) == 0);
	  if (cold && r0 == static_cast<size_t> (-1))
	    {
	      r0 = i;
	    }
	  else if (!cold && r0 != static_cast<size_t> (-1))
	    {
	      (void) posix_fadvise (fd, static_cast<off_t> (snap.alignedOff + r0 * osPg),
				    static_cast<off_t> ((i - r0) * osPg), POSIX_FADV_DONTNEED);
	      r0 = static_cast<size_t> (-1);
	    }
	}
    }

    int adviceFd (Volume &vol, bool canFadvise)
    {
      return canFadvise ? (vol.isTempPurpose () ? vol.rawFd () : vol.fd ()) : -1;
    }

    /* Pages of one volume read ahead of a probe. What was not in the page cache before goes back
     * right after the sector is read; the destructor returns what was asked for but not read.
     * The descriptor is looked up each time: a probe can open other volumes and close this one. */
    class ColdPrefetch
    {
      public:
	/* len bytes at the start of each sector. */
	ColdPrefetch (Volume &vol, bool canFadvise, size_t len)
	  : vol_ (vol), canFadvise_ (canFadvise),
	    sectBytes_ (static_cast<off_t> (kSectNPages) * vol.ioPageSize ()), len_ (len)
	{
	}

	~ColdPrefetch ()
	{
	  for (const auto &kv : asked_)
	    {
	      returnColdPages (fd (), kv.second);
	    }
	}

	ColdPrefetch (const ColdPrefetch &) = delete;
	ColdPrefetch &operator= (const ColdPrefetch &) = delete;

	bool usable () const { return fd () >= 0; }

	void ask (DKNSECTS sect)
	{
	  const off_t off = static_cast<off_t> (sect) * sectBytes_;
	  ColdRangeSnap snap;
	  if (snapshotColdPages (fd (), off, len_, snap))
	    {
	      asked_[sect] = std::move (snap);
	      (void) posix_fadvise (fd (), off, static_cast<off_t> (len_), POSIX_FADV_WILLNEED);
	    }
	}

	/* A sector that was not read ahead is looked at just before its read. */
	void beforeRead (DKNSECTS sect)
	{
	  haveLocal_ = (asked_.find (sect) == asked_.end ()
			&& snapshotColdPages (fd (), static_cast<off_t> (sect) * sectBytes_, len_, local_));
	}

	void afterRead (DKNSECTS sect)
	{
	  const auto it = asked_.find (sect);
	  if (it != asked_.end ())
	    {
	      returnColdPages (fd (), it->second);
	      asked_.erase (it);
	    }
	  else if (haveLocal_)
	    {
	      returnColdPages (fd (), local_);
	    }
	}

      private:
	int fd () const { return adviceFd (vol_, canFadvise_); }

	Volume &vol_;
	const bool canFadvise_;
	const off_t sectBytes_;
	const size_t len_;
	std::unordered_map<DKNSECTS, ColdRangeSnap> asked_;
	ColdRangeSnap local_;
	bool haveLocal_ = false;
    };

    /* First pass: runs of unowned sectors from pos on, at most n of them. */
    void askFirstPages (const Volume &vol, DKNSECTS pos, long n, ColdPrefetch &cold)
    {
      const auto &w = vol.write ();
      for (DKNSECTS ahead = pos; ahead < vol.nSectTotal () && n > 0;)
	{
	  const DKNSECTS run0 = ahead;
	  while (ahead < vol.nSectTotal () && n > 0 && w.stab[static_cast<size_t> (ahead)]
		 && w.owner[static_cast<size_t> (ahead)] < 0)
	    {
	      ahead++;
	      n--;
	    }
	  if (ahead > run0 && cold.usable ())
	    {
	      for (DKNSECTS pf = run0; pf < ahead; pf++)
		{
		  cold.ask (pf);
		}
	    }
	  else if (ahead == run0)
	    {
	      ahead++;
	    }
	}
    }

    /* Second pass: the next n unowned sectors, whole. */
    void askSectors (const Volume &vol, DKNSECTS pos, long n, ColdPrefetch &cold)
    {
      const auto &w = vol.write ();
      for (DKNSECTS ahead = pos; ahead < vol.nSectTotal () && n > 0; ahead++)
	{
	  if (w.stab[static_cast<size_t> (ahead)] && w.owner[static_cast<size_t> (ahead)] < 0 && cold.usable ())
	    {
	      cold.ask (ahead);
	      n--;
	    }
	}
    }

    long elapsedMs (const struct timespec &t0)
    {
      struct timespec tn;
      clock_gettime (CLOCK_MONOTONIC, &tn);
      return (tn.tv_sec - t0.tv_sec) * 1000 + (tn.tv_nsec - t0.tv_nsec) / 1000000;
    }

    /* A key is waiting on the terminal. */
    bool inputWaiting ()
    {
      fd_set rf;
      struct timeval tv = {0, 0};
      FD_ZERO (&rf);
      FD_SET (0, &rf);
      return select (1, &rf, nullptr, nullptr, &tv) > 0;
    }

    /* The const accessor does not mark entries dirty. */
    int countTracked (const FileRegistry &files)
    {
      int n = 0;
      for (int i = 0; i < files.writeCount (); i++)
	{
	  const FileEntry &fe = files.writeAt (i);
	  n += (!fe.isTombstone () && fe.tracked != 0) ? 1 : 0;
	}
      return n;
    }

    void releaseSector (SectorBuffers &w, size_t sid)
    {
      w.owner[sid] = -1;
      w.alloc[sid] = 0;
      w.pagebm[sid] = 0;
      if (sid < w.ownerUnverified.size ())
	{
	  w.ownerUnverified[sid] = 0;
	}
    }

    /* The page still is the header of the file with this VFID, but of another file than f. */
    bool hasNewIdentity (const FILE_HEADER &header, const FileEntry &f)
    {
      const FILE_HEADER *const fhead = &header;
      const OID newClassOid = FileEntry::extractClassOid (*fhead, f.ftype);
      const INT32 rawType = readRawFileType (*fhead);
      const BTID &ovfOwner = fhead->descriptor.btree_key_overflow.btid;
      const bool ovfOwnerChanged = f.ftype == FILE_BTREE_OVERFLOW_KEY
				   && (ovfOwner.vfid.volid != f.indexBtid.vfid.volid
				       || ovfOwner.vfid.fileid != f.indexBtid.vfid.fileid
				       || ovfOwner.root_pageid != f.indexBtid.root_pageid);
      return (rawType != static_cast<INT32> (f.ftype)) || ovfOwnerChanged
	     || (fhead->time_creation != f.timeCreation)
	     || (fhead->vpid_sticky_first.pageid != f.rootPage)
	     || !OID_EQ (&newClassOid, &f.classOid);
    }
  } // namespace

  FileDiscovery::FileDiscovery (VolumeRepository &vols, FileRegistry &files, bool noTracker, bool fullSweep)
    : vols_ (vols), files_ (files), noTracker_ (noTracker), fullSweep_ (fullSweep)
  {
  }

  void FileDiscovery::recordDupSector (INT16 volid, DKNSECTS sect) noexcept
  {
    if (writeDupSectorClaims_ == 0)
      {
	writeFirstDupVol_ = volid;
	writeFirstDupSect_ = sect;
      }
    writeDupSectorClaims_++;
  }

  void FileDiscovery::resetUnreservedSectors () noexcept
  {
    writeUnreservedSects_.clear ();
    writeUnreservedSeen_.clear ();
  }

  void FileDiscovery::recordUnreservedSector (const Volume &sv, DKNSECTS sect, int fileIdx)
  {
    if (sv.refreshSkipped () || sv.stabOutOfRange () || sv.isUnsupportedVersion ()
	|| sv.isUnsupportedStorageFormat () || fileIdx < 0)
      {
	return;
      }
    const VFID vfid = files_.writeAt (fileIdx).vfid;
    char key[64];
    std::snprintf (key, sizeof (key), "%d:%ld:%d:%d", static_cast<int> (sv.volId ()), static_cast<long> (sect),
		   static_cast<int> (vfid.volid), static_cast<int> (vfid.fileid));
    if (!writeUnreservedSeen_.insert (key).second)
      {
	return;
      }
    writeUnreservedSects_.push_back (UnreservedSectorClaim{sv.volId (), sect, fileIdx, vfid});
  }

  void FileDiscovery::publishDupStats ()
  {
    std::lock_guard<std::mutex> lk (diagMx_);
    firstDupVol_ = writeFirstDupVol_;
    firstDupSect_ = writeFirstDupSect_;
    dupSectorClaims_ = writeDupSectorClaims_;
    unreservedSects_ = writeUnreservedSects_;
  }

  void FileDiscovery::publishIoFail (INT16 volid, int err)
  {
    std::lock_guard<std::mutex> lk (diagMx_);
    lastIoFailVolId_ = volid;
    lastIoFailErrno_ = err;
  }

  /* The old bytes of a file header can stay in a page that was given to another use. */
  static bool isPlainTablePage (const char *iopage, PAGEID pageid, INT16 volid)
  {
    const auto *pr = reinterpret_cast<const FILEIO_PAGE_RESERVED *> (iopage);
    return pr->ptype == PAGE_FTAB && pr->pageid == pageid && pr->volid == volid && (pr->pflag & 0x3) == 0;
  }

  bool FileDiscovery::readFileHeader (Volume *vol, PAGEID pageid, int wantType, char *iopage)
  {
    const long writePages = (vol != nullptr) ? static_cast<long> (vol->writeNSectTotal ()) * kSectNPages : 0;
    if (vol == nullptr || pageid <= vol->sysLastPage () || static_cast<long> (pageid) >= writePages
	|| !vol->readIoPage (pageid, iopage))
      {
	return false;
      }
    const auto *fhead = reinterpret_cast<const FILE_HEADER *> (iopage + userAreaOffset ());
    if (!isPlainTablePage (iopage, pageid, vol->volId ()) || fhead->self.fileid != pageid
	|| fhead->self.volid != vol->volId ())
      {
	return false;
      }
    const INT32 rawType = readRawFileType (*fhead);
    const int ftLimit = fileTypeLimitForFormat (vol->storageFormat ());
    if (rawType < static_cast<INT32> (FILE_TRACKER) || rawType >= static_cast<INT32> (ftLimit)
	|| fhead->n_sector_total <= 0)
      {
	return false;
      }
    return (wantType == FILE_LAST || rawType == static_cast<INT32> (wantType));
  }

  /* Returns true ONLY when the entire extdata chain completed cleanly to VPID_ISNULL
   * without encountering a missing, refresh-skipped, or out-of-range volume/sector.
   * Returning false lets callers invalidate hdrLsa so partial tables are never cached
   * across volume arrival, recovery, or live extension. */
  bool FileDiscovery::walkExtdata (Volume &vol, const char *iopage, int offset, bool isPartial, int fileIdx,
				   bool skipPreserved)
  {
    const int prv = userAreaOffset ();
    std::vector<char> cur (static_cast<size_t> (vols_.maxIoPageSize ()));
    Volume *curVol = &vol;
    std::memcpy (cur.data (), iopage, static_cast<size_t> (vol.ioPageSize ()));

    std::unordered_set<uint64_t> seen;
    auto vpidKey = [] (INT16 vid, PAGEID pid) noexcept -> uint64_t {
      return (static_cast<uint64_t> (static_cast<uint16_t> (vid)) << 32)
	     | static_cast<uint64_t> (static_cast<uint32_t> (pid));
    };
    PAGEID curPageId = files_.writeAt (fileIdx).vfid.fileid;
    bool sawSkippedVol = false; /* the list is not complete: do not cache it */

    for (int guard = 0; guard < 1000000; guard++)
      {
	if (!seen.insert (vpidKey (curVol->volId (), curPageId)).second)
	  {
	    return false;
	  }
	const int expectedSize = isPartial ? static_cast<int> (sizeof (FILE_PARTIAL_SECTOR))
					   : static_cast<int> (sizeof (VSID));
	const int userLim = prv + curVol->userSize ();
	if (offset < 0 || prv + offset + static_cast<int> (sizeof (FILE_EXTENSIBLE_DATA)) > userLim)
	  {
	    return false;
	  }
	const auto *extdata = reinterpret_cast<const FILE_EXTENSIBLE_DATA *> (cur.data () + prv + offset);
	const int alignedHdr = static_cast<int> (DB_ALIGN (sizeof (FILE_EXTENSIBLE_DATA), MAX_ALIGNMENT));
	const char *items = reinterpret_cast<const char *> (extdata) + alignedHdr;
	if (extdata->size_of_item != expectedSize || extdata->n_items < 0
	    || prv + offset + alignedHdr + static_cast<int64_t> (extdata->n_items) * expectedSize > userLim)
	  {
	    return false;
	  }

	FileEntry &f = files_.writeAt (fileIdx);
	for (int i = 0; i < extdata->n_items; i++)
	  {
	    VSID vsid;
	    uint64_t bitmap = ~static_cast<uint64_t> (0);
	    int npages = kSectNPages;
	    if (isPartial)
	      {
		FILE_PARTIAL_SECTOR partsect;
		std::memcpy (&partsect, items + i * expectedSize, sizeof (partsect));
		vsid = partsect.vsid;
		bitmap = partsect.page_bitmap;
		npages = __builtin_popcountll (bitmap);
	      }
	    else
	      {
		std::memcpy (&vsid, items + i * expectedSize, sizeof (vsid));
	      }

	    Volume *sv = vols_.findByVolId (vsid.volid);
	    if (sv != nullptr && sv->refreshSkipped ())
	      {
		sawSkippedVol = true;
		if (!skipPreserved && vsid.sectid >= 0 && vsid.sectid < sv->writeNSectTotal ())
		  {
		    const auto &w = sv->write ();
		    const size_t sid = static_cast<size_t> (vsid.sectid);
		    if (w.owner[sid] == fileIdx)
		      {
			f.sectorsSeen++;
			f.allocPages += w.alloc[sid];
			f.sects.push_back (SectorRef{vsid.volid, vsid.sectid, w.pagebm[sid]});
		      }
		  }
		continue;
	      }
	    if (sv != nullptr && vsid.sectid >= 0 && vsid.sectid < sv->writeNSectTotal ())
	      {
		auto &w = sv->write ();
		const size_t sid = static_cast<size_t> (vsid.sectid);
		if (!w.stab[sid] || (w.owner[sid] >= 0 && w.owner[sid] != fileIdx))
		  {
		    if (!w.stab[sid])
		      {
			recordUnreservedSector (*sv, vsid.sectid, fileIdx);
		      }
		    else if (w.owner[sid] >= 0 && w.owner[sid] != fileIdx)
		      {
			recordDupSector (sv->volId (), vsid.sectid);
		      }
		    /* the sector table can reach the disk after this header: read the file again next time */
		    sawSkippedVol = true;
		    continue;
		  }
		if (w.owner[sid] != fileIdx)
		  {
		    w.pagebm[sid] = bitmap;
		    w.alloc[sid] = npages;
		    std::atomic_thread_fence (std::memory_order_release);
		    w.owner[sid] = fileIdx;
		    f.sectorsSeen++;
		    f.allocPages += npages;
		    f.sects.push_back (SectorRef{vsid.volid, vsid.sectid, bitmap});
		  }
		else
		  {
		    const int prevAlloc = w.alloc[sid];
		    w.pagebm[sid] |= bitmap;
		    const int nextAlloc = __builtin_popcountll (w.pagebm[sid]);
		    w.alloc[sid] = nextAlloc;
		    f.allocPages += (nextAlloc - prevAlloc);
		    for (auto &sr : f.sects)
		      {
			if (sr.volid == vsid.volid && sr.sectid == vsid.sectid)
			  {
			    sr.bitmap = w.pagebm[sid];
			    break;
			  }
		      }
		  }
	      }
	    else
	      {
		sawSkippedVol = true;
	      }
	  }

	const VPID next = extdata->vpid_next;
	if (VPID_ISNULL (&next))
	  {
	    return !sawSkippedVol;
	  }
	curVol = vols_.findByVolId (next.volid);
	if (curVol == nullptr || next.pageid < 0 || !curVol->readIoPage (next.pageid, cur.data ()))
	  {
	    return false;
	  }
	const auto *npr = reinterpret_cast<const FILEIO_PAGE_RESERVED *> (cur.data ());
	if (npr->ptype != PAGE_FTAB || npr->pageid != next.pageid || npr->volid != curVol->volId ()
	    || (npr->pflag & 0x3) != 0)
	  {
	    return false;
	  }
	const uint64_t tableLsa = LsaUtil::headerLsaForCache (cur.data ());
	if (tableLsa == 0)
	  {
	    sawSkippedVol = true;
	  }
	files_.writeAt (fileIdx).tablePages.push_back (TablePageRef{next, tableLsa});
	curPageId = next.pageid;
	offset = 0;
      }
    return false;
  }

  /* A chained table page can reach the disk after the header page: compare its LSA too. */
  bool FileDiscovery::tablePagesUnchanged (const FileEntry &f)
  {
    for (const auto &tp : f.tablePages)
      {
	Volume *vol = vols_.findByVolId (tp.vpid.volid);
	FILEIO_PAGE_RESERVED pr;
	if (vol == nullptr
	    || vol->readRaw (&pr, sizeof (pr), static_cast<off_t> (tp.vpid.pageid) * vol->ioPageSize ())
		 != static_cast<ssize_t> (sizeof (pr))
	    || std::memcmp (&pr.lsa, &tp.lsa, sizeof (tp.lsa)) != 0)
	  {
	    return false;
	  }
      }
    return true;
  }

  int FileDiscovery::tryFileHeader (Volume &vol, PAGEID pageid, const char *iopage)
  {
    const auto *fhead = reinterpret_cast<const FILE_HEADER *> (iopage + userAreaOffset ());
    if (fhead->self.fileid != pageid || fhead->self.volid != vol.volId ())
      {
	return -1;
      }
    const INT32 rawType = readRawFileType (*fhead);
    const int ftLimit = fileTypeLimitForFormat (vol.storageFormat ());
    if (rawType < static_cast<INT32> (FILE_TRACKER) || rawType >= static_cast<INT32> (ftLimit)
	|| fhead->n_page_total < 0 || fhead->n_sector_total <= 0)
      {
	return -1;
      }
    int idx = files_.writeFind (vol.volId (), pageid);
    if (idx < 0)
      {
	idx = files_.writeAdd (*fhead, vol.storageFormat ());
	if (idx < 0)
	  {
	    return -1;
	  }
      }
    else
      {
	files_.writeAt (idx).fillFromHeader (*fhead, vol.storageFormat ());
      }
    FileEntry &f = files_.writeAt (idx);
    f.sects.clear ();
    f.tablePages.clear ();
    f.sectorsSeen = 0;
    f.allocPages = 0;
    f.refreshedGen = rfEpoch_;
    bool complete = true;
    if (fhead->offset_to_partial_ftab >= 0)
      {
	if (!walkExtdata (vol, iopage, fhead->offset_to_partial_ftab, true, idx))
	  {
	    complete = false;
	  }
      }
    if (fhead->offset_to_full_ftab >= 0)
      {
	if (!walkExtdata (vol, iopage, fhead->offset_to_full_ftab, false, idx))
	  {
	    complete = false;
	  }
      }
    f.hdrLsa = complete ? LsaUtil::headerLsaForCache (iopage) : 0;
    return idx;
  }

  void FileDiscovery::probeSector (Volume &vol, DKNSECTS s, char *iopage, int npages, IoThrottle *throttle)
  {
    for (int pg = 0; pg < npages; pg++)
      {
	if (throttle != nullptr && !throttle->consume (static_cast<size_t> (vol.ioPageSize ()), stopFlag_))
	  {
	    return;
	  }
	FILEIO_PAGE_RESERVED prvArea;
	const long lp = static_cast<long> (s) * kSectNPages + pg;
	if (lp > INT32_MAX)
	  {
	    return;
	  }
	const PAGEID pageid = static_cast<PAGEID> (lp);
	if (pageid <= vol.sysLastPage ())
	  {
	    continue;
	  }
	if (vol.readRaw (&prvArea, sizeof (prvArea), static_cast<off_t> (pageid) * vol.ioPageSize ())
	    != static_cast<ssize_t> (sizeof (prvArea)))
	  {
	    return;
	  }
	if ((prvArea.pflag & 0x3) != 0)
	  {
	    vol.recordTdePage (s, pg);
	    continue;
	  }
	if (prvArea.ptype != PAGE_FTAB || prvArea.pageid != pageid || prvArea.volid != vol.volId ())
	  {
	    continue;
	  }
	if (files_.writeFind (vol.volId (), pageid) < 0 && vol.readIoPage (pageid, iopage))
	  {
	    (void) tryFileHeader (vol, pageid, iopage);
	  }
      }
  }

  bool FileDiscovery::locateTracker (VPID &firstOut, std::string &whyOut)
  {
    Volume *vol0 = vols_.findByVolId (0);
    if (vol0 == nullptr)
      {
	whyOut = "volume 0 is not open";
	return false;
      }
    const int prv = userAreaOffset ();
    const size_t maxIo = static_cast<size_t> (vols_.maxIoPageSize ());
    std::vector<char> page (maxIo);
    std::vector<char> hpage (maxIo);
    if (!vol0->readIoPage (0, page.data ()))
      {
	whyOut = "volume 0 header could not be read";
	return false;
      }

    int shifts[2] = {0, -8};
    int nshift = 1;
    if (vols_.layout () == VolumeLayout::V114Plus)
      {
	shifts[0] = 0;
	nshift = 1;
      }
    else if (vols_.layout () == VolumeLayout::Unknown)
      {
	shifts[0] = 0;
	shifts[1] = -8;
	nshift = 2;
      }
    else
      {
	shifts[0] = -8;
	nshift = 1;
      }

    HFID hfid;
    int bootIdx = -1;
    for (int si = 0; si < nshift && bootIdx < 0; si++)
      {
	std::memcpy (&hfid, page.data () + prv + offsetof (DISK_VOLUME_HEADER, boot_hfid) + shifts[si], sizeof (hfid));
	if (hfid.vfid.volid != 0 || hfid.vfid.fileid <= 0 || hfid.hpgid <= 0)
	  {
	    continue;
	  }
	if (!readFileHeader (vol0, hfid.vfid.fileid, FILE_HEAP, hpage.data ()))
	  {
	    continue;
	  }
	bootIdx = files_.writeFind (0, hfid.vfid.fileid);
	if (bootIdx < 0 || files_.writeAt (bootIdx).sects.empty ())
	  {
	    const int ti = tryFileHeader (*vol0, hfid.vfid.fileid, hpage.data ());
	    if (bootIdx < 0)
	      {
		bootIdx = ti;
	      }
	  }
      }
    if (bootIdx < 0)
      {
	whyOut = "boot heap not found from the volume 0 header";
	return false;
      }

    const auto bootSects = files_.writeAt (bootIdx).sects;
    bool found = false;
    for (size_t si = 0; si < bootSects.size () && !found; si++)
      {
	const auto &sr = bootSects[si];
	Volume *svp = vols_.findByVolId (sr.volid);
	if (svp == nullptr || sr.sectid < 0 || sr.sectid >= svp->writeNSectTotal ())
	  {
	    continue;
	  }
	Volume &sv = *svp;
	const DKNSECTS s = sr.sectid;
	for (int pg = 0; pg < kSectNPages && !found; pg++)
	  {
	    const long lp = static_cast<long> (s) * kSectNPages + pg;
	    if (lp > INT32_MAX)
	      {
		break;
	      }
	    const PAGEID pageid = static_cast<PAGEID> (lp);
	    if (((sr.bitmap >> pg) & 1) == 0 || (&sv == vol0 && pageid == hfid.vfid.fileid)
		|| !sv.readIoPage (pageid, page.data ()))
	      {
		continue;
	      }
	    const auto *pr = reinterpret_cast<const FILEIO_PAGE_RESERVED *> (page.data ());
	    const auto *sph = reinterpret_cast<const SPAGE_HEADER *> (page.data () + prv);
	    if (pr->ptype != PAGE_HEAP || pr->pageid != pageid || pr->volid != sv.volId ()
		|| sph->num_slots <= 1 || sph->num_slots > sv.userSize () / static_cast<int> (sizeof (SPAGE_SLOT)))
	      {
		continue;
	      }
	    for (int slotid = 1; slotid < sph->num_slots && !found; slotid++)
	      {
		const auto *slot = reinterpret_cast<const SPAGE_SLOT *> (page.data () + prv + sv.userSize ()
									 - sizeof (SPAGE_SLOT))
				   - slotid;
		if (slot->record_type != REC_HOME || slot->record_length < sizeof (VFID)
		    || slot->offset_to_record == 0
		    || slot->offset_to_record + sizeof (VFID) > static_cast<unsigned> (sv.userSize ()))
		  {
		    continue;
		  }
		VFID cand;
		std::memcpy (&cand, page.data () + prv + slot->offset_to_record, sizeof (cand));
		if (cand.volid != 0 || cand.fileid <= 0
		    || !readFileHeader (vol0, cand.fileid, FILE_TRACKER, hpage.data ()))
		  {
		    continue;
		  }
		firstOut = reinterpret_cast<const FILE_HEADER *> (hpage.data () + prv)->vpid_sticky_first;
		found = !VPID_ISNULL (&firstOut);
		if (found)
		  {
		    int ti = files_.writeFind (0, cand.fileid);
		    if (ti < 0)
		      {
			ti = tryFileHeader (*vol0, cand.fileid, hpage.data ());
		      }
		    if (ti >= 0)
		      {
			files_.writeAt (ti).tracked = 1;
			files_.setWriteTrackerSelfIndex (ti);
		      }
		  }
	      }
	  }
      }
    if (!found)
      {
	whyOut = "no record of the boot heap names a FILE_TRACKER header";
      }
    return found;
  }

  int FileDiscovery::walkTracker (const VPID &first, std::string &whyOut)
  {
    const int prv = userAreaOffset ();
    const size_t maxIo = static_cast<size_t> (vols_.maxIoPageSize ());
    std::vector<char> page (maxIo);
    std::vector<char> hpage (maxIo);

    rfTrackerWalked_ = false;
    if (!trkPages_.empty ())
      {
	bool same = true;
	for (size_t k = 0; k < trkPages_.size () && same; k++)
	  {
	    if (isStopped ())
	      {
		return -1;
	      }
	    Volume *vol = vols_.findByVolId (trkPages_[k].volid);
	    FILEIO_PAGE_RESERVED pr;
	    same = (vol != nullptr
		    && vol->readRaw (&pr, sizeof (pr), static_cast<off_t> (trkPages_[k].pageid) * vol->ioPageSize ())
			 == static_cast<ssize_t> (sizeof (pr))
		    && pr.pageid == trkPages_[k].pageid && pr.volid == vol->volId ());
	    if (same)
	      {
		uint64_t lsa = 0;
		std::memcpy (&lsa, &pr.lsa, sizeof (lsa));
		same = (lsa == trkLsa_[k]);
	      }
	  }
	if (same)
	  {
	    return 0;
	  }
      }

    rfTrackerWalked_ = true;
    trkPages_.clear ();
    trkLsa_.clear ();
    trkGen_++;

    VPID cur = first;
    int registered = 0;
    bool sawSkippedItem = false;
    bool tdeTracker = false;
    std::vector<VPID> seen;

    for (int guard = 0; guard < 4096 && !VPID_ISNULL (&cur); guard++)
      {
	if (isStopped ())
	  {
	    invalidateTrackerCache ();
	    return -1;
	  }
	Volume *vol = vols_.findByVolId (cur.volid);
	if (vol == nullptr || !vol->readIoPage (cur.pageid, page.data ()))
	  {
	    break;
	  }
	const auto *pr = reinterpret_cast<const FILEIO_PAGE_RESERVED *> (page.data ());
	if ((pr->pflag & 0x3) != 0)
	  {
	    tdeTracker = true;
	    break;
	  }
	const auto *extdata = reinterpret_cast<const FILE_EXTENSIBLE_DATA *> (page.data () + prv);
	const int alignedHdr = static_cast<int> (DB_ALIGN (sizeof (FILE_EXTENSIBLE_DATA), MAX_ALIGNMENT));
	const char *items = reinterpret_cast<const char *> (extdata) + alignedHdr;
	const int userLim = prv + vol->userSize ();
	if (pr->ptype != PAGE_FTAB || pr->pageid != cur.pageid || pr->volid != vol->volId ()
	    || extdata->size_of_item != static_cast<int> (sizeof (TrackItem)) || extdata->n_items < 0
	    || prv + alignedHdr > userLim)
	  {
	    break;
	  }
	const int maxItems = (userLim - prv - alignedHdr) / static_cast<int> (sizeof (TrackItem));
	int itemCount = extdata->n_items;
	if (itemCount > maxItems)
	  {
	    itemCount = maxItems;
	    sawSkippedItem = true;
	  }

	bool cycle = false;
	for (const auto &sp : seen)
	  {
	    if (VPID_EQ (&sp, &cur))
	      {
		cycle = true;
		break;
	      }
	  }
	if (cycle)
	  {
	    break;
	  }
	seen.push_back (cur);

	uint64_t lsa = 0;
	std::memcpy (&lsa, &pr->lsa, sizeof (lsa));
	trkPages_.push_back (cur);
	trkLsa_.push_back (lsa);

	for (int i = 0; i < itemCount; i++)
	  {
	    if (isStopped ())
	      {
		invalidateTrackerCache ();
		return -1;
	      }
	    TrackItem it;
	    std::memcpy (&it, items + i * sizeof (it), sizeof (it));
	    Volume *fv = vols_.findByVolId (it.volid);
	    if (fv == nullptr)
	      {
		sawSkippedItem = true;
		continue;
	      }
	    int idx = files_.writeFind (it.volid, it.fileid);
	    if (idx < 0)
	      {
		if (fv->refreshSkipped ())
		  {
		    sawSkippedItem = true;
		    continue;
		  }
		if (!readFileHeader (fv, it.fileid, FILE_LAST, hpage.data ()))
		  {
		    sawSkippedItem = true;
		    continue;
		  }
		idx = tryFileHeader (*fv, it.fileid, hpage.data ());
		if (idx < 0)
		  {
		    sawSkippedItem = true;
		    continue;
		  }
		registered++;
	      }
	    FileEntry &fe = files_.writeAt (idx);
	    fe.tracked = (it.isMarkedDeleted && (it.type == FILE_HEAP || it.type == FILE_HEAP_REUSE_SLOTS)) ? 2 : 1;
	    fe.trkSeen = trkGen_;
	  }
	cur = extdata->vpid_next;
      }

    if (!seen.empty () && VPID_ISNULL (&cur))
      {
	for (int k = 0; k < files_.writeCount (); k++)
	  {
	    if ((k & 63) == 0 && isStopped ())
	      {
		invalidateTrackerCache ();
		return -1;
	      }
	    FileEntry &fe = files_.writeAt (k);
	    if (!fe.isTombstone () && fe.trkSeen != trkGen_ && k != files_.writeTrackerSelfIndex ())
	      {
		if (fe.tracked != 0)
		  {
		    fe.hdrLsa = 0;
		  }
		fe.tracked = 0;
	      }
	  }
	if (sawSkippedItem)
	  {
	    invalidateTrackerCache ();
	  }
      }
    else
      {
	/* Incomplete walk (torn page, read error, cycle, or guard hit):
	 * never keep a truncated prefix as a valid tracker state. */
	trkPages_.clear ();
	trkLsa_.clear ();
	whyOut = tdeTracker ? "tracker page is TDE encrypted (cannot read)"
			    : (seen.empty () ? "first tracker page is not a tracker page"
					     : "tracker chain incomplete (torn page or read error)");
	return -1;
      }

    return registered;
  }

  void FileDiscovery::discoverTracker ()
  {
    if (noTracker_ || trackerState () != 0)
      {
	return;
      }
    std::string why;
    if (!locateTracker (trackerFirst_, why))
      {
	trackerWhy_ = why;
	trackerState_.store (-1, std::memory_order_release);
	return;
      }
    if (walkTracker (trackerFirst_, why) < 0)
      {
	trackerWhy_ = why;
	trackerState_.store (-1, std::memory_order_release);
	return;
      }
    filesTracked_.store (countTracked (files_), std::memory_order_relaxed);
    trackerState_.store (1, std::memory_order_release);
  }

  void FileDiscovery::sampleTde (Volume &vol)
  {
    DKNSECTS step = vol.nSectTotal () / kTdeSampleSectors;
    if (step < 1)
      {
	step = 1;
      }
    const auto &w = vol.write ();
    for (DKNSECTS s = 0; s < vol.nSectTotal (); s += step)
      {
	const long lp = static_cast<long> (s) * kSectNPages;
	if (lp > INT32_MAX || !w.stab[static_cast<size_t> (s)] || w.owner[static_cast<size_t> (s)] < 0
	    || static_cast<PAGEID> (lp) <= vol.sysLastPage ())
	  {
	    continue;
	  }
	FILEIO_PAGE_RESERVED prvArea;
	const PAGEID pageid = static_cast<PAGEID> (lp);
	if (vol.readRaw (&prvArea, sizeof (prvArea), static_cast<off_t> (pageid) * vol.ioPageSize ())
	    != static_cast<ssize_t> (sizeof (prvArea)))
	  {
	    return;
	  }
	if ((prvArea.pflag & 0x3) != 0 && prvArea.pageid == pageid && prvArea.volid == vol.volId ())
	  {
	    vol.recordTdePage (s, 0);
	  }
      }
  }

  long FileDiscovery::countUnownedSectors () const noexcept
  {
    long n = 0;
    for (int vi = 0; vi < vols_.count (); vi++)
      {
	const Volume &v = vols_.at (vi);
	if (v.stabOutOfRange ())
	  {
	    continue;
	  }
	const auto &w = v.write ();
	for (DKNSECTS s = 0; s < v.nSectTotal (); s++)
	  {
	    if (w.stab[static_cast<size_t> (s)] && w.owner[static_cast<size_t> (s)] < 0 && !v.isSystemSector (s))
	      {
		n++;
	      }
	  }
      }
    return n;
  }

  bool FileDiscovery::discoverFromPass (int firstPass)
  {
    if (firstPass == 0)
      {
	writeDupSectorClaims_ = 0;
	writeFirstDupVol_ = -1;
	writeFirstDupSect_ = -1;
	resetUnreservedSectors ();
	discoverTracker ();
      }
    for (int pass = firstPass; pass < 2; pass++)
      {
	if (pass == 1 && !fullSweep_)
	  {
	    const long left = countUnownedSectors ();
	    sweepLeft_ = (left > kAutoSweepMax) ? left : 0;
	    if (left == 0 || left > kAutoSweepMax)
	      {
		break;
	      }
	  }
	for (int vi = 0; vi < vols_.count (); vi++)
	  {
	    Volume &vol = vols_.at (vi);
	    const auto &w = vol.write ();
	    std::vector<char> iopage (static_cast<size_t> (vol.ioPageSize ()));
	    const bool canFadvise = vol.mincoreTrusted ();
	    std::unordered_map<DKNSECTS, ColdRangeSnap> pfCold;
	    DKNSECTS pfTo = 0;
	    const int pfWindow = (pass == 0) ? 32 : 2;
	    for (DKNSECTS s = 0; s < vol.nSectTotal (); s++)
	      {
		if (!w.stab[static_cast<size_t> (s)] || w.owner[static_cast<size_t> (s)] >= 0)
		  {
		    continue;
		  }
		/* Rolling small lookahead window avoids flooding the kernel page cache on huge volumes.
		 * Only prefetch and DONTNEED when mincore is trusted, returning only previously-cold pages. */
		if (canFadvise && s >= pfTo)
		  {
		    const int vfd = vol.isTempPurpose () ? vol.rawFd () : vol.fd ();
		    int n = 0;
		    for (DKNSECTS a = s; a < vol.nSectTotal () && n < pfWindow; a++)
		      {
			if (w.stab[static_cast<size_t> (a)] && w.owner[static_cast<size_t> (a)] < 0)
			  {
			    const long lpg = static_cast<long> (a) * kSectNPages;
			    if (lpg <= INT32_MAX && vfd >= 0)
			      {
				const off_t off = static_cast<off_t> (lpg) * vol.ioPageSize ();
				const size_t len = (pass == 0) ? static_cast<size_t> (vol.ioPageSize ())
							       : static_cast<size_t> (kSectNPages) * static_cast<size_t> (vol.ioPageSize ());
				ColdRangeSnap snap;
				if (snapshotColdPages (vfd, off, len, snap))
				  {
				    pfCold[a] = std::move (snap);
				    (void) posix_fadvise (vfd, off, static_cast<off_t> (len), POSIX_FADV_WILLNEED);
				  }
				n++;
			      }
			  }
			pfTo = a + 1;
		      }
		  }
		if (pass == 0)
		  {
		    probeSectors_.fetch_add (1, std::memory_order_relaxed);
		  }
		probeSector (vol, s, iopage.data (), (pass == 0) ? 1 : kSectNPages);
		if (canFadvise)
		  {
		    auto it = pfCold.find (s);
		    if (it != pfCold.end ())
		      {
			const int vfd = vol.isTempPurpose () ? vol.rawFd () : vol.fd ();
			returnColdPages (vfd, it->second);
			pfCold.erase (it);
		      }
		  }
	      }
	    if (canFadvise && !pfCold.empty ())
	      {
		const int vfd = vol.isTempPurpose () ? vol.rawFd () : vol.fd ();
		for (const auto &kv : pfCold)
		  {
		    returnColdPages (vfd, kv.second);
		  }
	      }
	    if (pass == 0)
	      {
		sampleTde (vol);
	      }
	  }
      }
    publishDupStats ();
    return true;
  }

  bool FileDiscovery::discoverAll ()
  {
    const bool ok = discoverFromPass (0);
    hasPrevRefreshSnap_ = false; /* data came from open time: let the first refresh arm */
    return ok;
  }

  namespace
  {
    bool isRacyMtime (const struct timespec &mtime, const struct timespec &nowTs) noexcept
    {
      /* Future timestamps cannot be trusted as settled writes. */
      if (mtime.tv_sec > nowTs.tv_sec || (mtime.tv_sec == nowTs.tv_sec && mtime.tv_nsec > nowTs.tv_nsec))
	{
	  return true;
	}
      const int64_t secDiff = static_cast<int64_t> (nowTs.tv_sec) - static_cast<int64_t> (mtime.tv_sec);
      if (secDiff >= 2)
	{
	  return false;
	}
      const int64_t ageNs = secDiff * 1000000000LL
			    + (static_cast<int64_t> (nowTs.tv_nsec) - static_cast<int64_t> (mtime.tv_nsec));
      /* Whole-second FS (tv_nsec == 0) needs a 1s guard; sub-second FS needs a 50ms guard
       * to cover coarse kernel filesystem clock ticks (~4ms) without trusting same-tick writes. */
      const int64_t threshNs = (mtime.tv_nsec == 0) ? 1000000000LL : 50000000LL;
      return ageNs < threshNs;
    }

    /* Local filesystems whose mtime this kernel stamps itself on every write. Network and
     * FUSE filesystems may cache or invent it, so anything not listed is not trusted. */
    bool isTrustedMtimeFs (unsigned long magic)
    {
      switch (magic)
	{
	case 0xEF53UL:		/* ext2, ext3, ext4 */
	case 0x58465342UL:	/* xfs */
	case 0x9123683EUL:	/* btrfs */
	case 0x01021994UL:	/* tmpfs */
	case 0x794C7630UL:	/* overlay */
	  return true;
	default:
	  return false;
	}
    }
  } // namespace

  std::string FileDiscovery::resolveLgatPath () const
  {
    return vols_.activeLogPath ();
  }

  FileDiscovery::FullPass FileDiscovery::captureVolSigs (std::vector<VolStatSig> &out)
  {
    out.clear ();
    struct timespec nowTs{};
    if (clock_gettime (CLOCK_REALTIME, &nowTs) != 0)
      {
	return FullPass::StatFailed;
      }
    out.reserve (static_cast<size_t> (vols_.count ()));
    for (int vi = 0; vi < vols_.count (); vi++)
      {
	const Volume &vol = vols_.at (vi);
	if (vol.isTempPurpose () || vol.stabOutOfRange ())
	  {
	    return FullPass::TempVolume;
	  }
	struct stat st{};
	struct statfs sf{};
	const int rfd = vol.rawFd ();
	if ((rfd >= 0 ? fstatfs (rfd, &sf) : statfs (vol.path ().c_str (), &sf)) != 0)
	  {
	    return FullPass::StatFailed;
	  }
	if (!isTrustedMtimeFs (static_cast<unsigned long> (sf.f_type)))
	  {
	    rfFsMagic_.store (static_cast<unsigned long> (sf.f_type), std::memory_order_relaxed);
	    return FullPass::UnverifiedFs;
	  }
	if ((rfd >= 0 ? fstat (rfd, &st) : stat (vol.path ().c_str (), &st)) != 0)
	  {
	    return FullPass::StatFailed;
	  }
	if (isRacyMtime (st.st_mtim, nowTs))
	  {
	    return FullPass::RecentWrite;
	  }
	VolStatSig sig;
	sig.volid = vol.volId ();
	sig.instanceId = vol.instanceId ();
	sig.nSectTotal = vol.nSectTotal ();
	sig.size = static_cast<int64_t> (st.st_size);
	sig.mtimeSec = static_cast<int64_t> (st.st_mtim.tv_sec);
	sig.mtimeNsec = static_cast<int64_t> (st.st_mtim.tv_nsec);
	out.push_back (sig);
      }
    return out.empty () ? FullPass::StatFailed : FullPass::None;
  }

  std::string FileDiscovery::lastRefreshModeText () const
  {
    switch (rfFullPass_.load (std::memory_order_relaxed))
      {
      case FullPass::NotRun:
	return "not refreshed yet";
      case FullPass::None:
	return "nothing re-read (log and volumes unchanged since the last refresh)";
      case FullPass::SkippedVolume:
	return "all files checked (a volume was skipped)";
      case FullPass::LogUnreadable:
	return "all files checked (active log header not readable)";
      case FullPass::TempVolume:
	return "all files checked (temporary-purpose or out-of-range volume open)";
      case FullPass::UnverifiedFs:
	{
	  char b[128];
	  std::snprintf (b, sizeof (b), "all files checked (filesystem type 0x%lx is not on the verified local list)",
			 rfFsMagic_.load (std::memory_order_relaxed));
	  return b;
	}
      case FullPass::StatFailed:
	return "all files checked (volume status not readable)";
      case FullPass::RecentWrite:
	return "all files checked (a volume was written moments ago)";
      case FullPass::FirstRefresh:
	return "all files checked (first refresh after open or scan)";
      case FullPass::IncompleteFile:
	return "all files checked (a file's sector list could not be confirmed)";
      case FullPass::Changed:
	return "all files checked (log or volumes changed)";
      }
    return {};
  }

  void FileDiscovery::captureRefreshSnap (bool hadSkipped)
  {
    /* Arm only with the signature taken before this refresh read the volumes. A skipped
     * volume has no signature, so a change in it would go unseen: stay off. */
    hasPrevRefreshSnap_ = false;
    prevHadSkipped_ = hadSkipped || !vols_.skipped ().empty ();
    if (prevHadSkipped_ || !preReadOk_)
      {
	return;
      }
    prevVolSig_ = preSig_;
    prevLogLsa_ = preLsa_;
    hasPrevRefreshSnap_ = true;
  }

  bool FileDiscovery::tryGlobalRefreshShortCircuit ()
  {
    rfShortCircuited_ = false;
    preReadOk_ = false;
    const auto fullPass = [this] (FullPass why)
    {
      rfFullPass_.store (why, std::memory_order_relaxed);
      return false;
    };
    if (!vols_.skipped ().empty () || vols_.count () == 0)
      {
	return fullPass (FullPass::SkippedVolume);
      }
    const std::string lg = resolveLgatPath ();
    if (lg.empty () || !DatabaseConfig::readActiveLogLsa (lg, preLsa_))
      {
	return fullPass (FullPass::LogUnreadable);
      }
    const FullPass sigState = captureVolSigs (preSig_);
    if (sigState != FullPass::None)
      {
	return fullPass (sigState);
      }
    preReadOk_ = true;
    if (!hasPrevRefreshSnap_)
      {
	return fullPass (prevHadSkipped_ ? FullPass::SkippedVolume : FullPass::FirstRefresh);
      }
    if (!(preLsa_ == prevLogLsa_) || preSig_ != prevVolSig_)
      {
	return fullPass (FullPass::Changed);
      }
    long activeFiles = 0;
    const FileRegistry &files = files_;	/* the const accessor does not mark entries dirty */
    const int nf = files.writeCount ();
    for (int fi = 0; fi < nf; fi++)
      {
	if (files.writeAt (fi).isTombstone ())
	  {
	    continue;
	  }
	if (files.writeAt (fi).hdrLsa == 0)
	  {
	    return fullPass (FullPass::IncompleteFile);
	  }
	activeFiles++;
      }
    for (int vi = 0; vi < vols_.count (); vi++)
      {
	vols_.at (vi).preserveReadIntoWrite ();
      }
    rfCached_ = activeFiles;
    rfWalked_ = 0;
    rfTrackerWalked_ = false;
    rfShortCircuited_ = true;
    rfFullPass_.store (FullPass::None, std::memory_order_relaxed);
    publishIoFail (-1, 0);
    return true;
  }

  void FileDiscovery::beginProgressive ()
  {
    writeDupSectorClaims_ = 0;
    writeFirstDupVol_ = -1;
    writeFirstDupSect_ = -1;
    resetUnreservedSectors ();
    publishDupStats ();
    scanPosByVol_.clear ();
    pass1PosByVol_.clear ();
    pass1Active_ = false;
    int64_t total = 0;
    scanProbed_.store (0, std::memory_order_relaxed);
    scanSliceGen_.fetch_add (1, std::memory_order_relaxed);
    scanPref_.store (0, std::memory_order_relaxed);
    trackerDoneInProgressive_ = false;
    for (int vi = 0; vi < vols_.count (); vi++)
      {
	const Volume &v = vols_.at (vi);
	scanPosByVol_[v.volId ()] = ScanCursor{v.instanceId (), 0};
	for (DKNSECTS s = 0; s < v.nSectTotal (); s++)
	  {
	    total += v.read ().stab[static_cast<size_t> (s)];
	  }
      }
    scanTotal_.store (total, std::memory_order_relaxed);
    /* Tracker discovery is deferred to the first progressive slice on Worker A
     * so the first TUI frame paints immediately and respects backup/recovery hold. */
    scanActive_.store (true, std::memory_order_relaxed);
  }

  void FileDiscovery::syncVolumeList ()
  {
    std::unordered_set<INT16> liveIds;
    liveIds.reserve (static_cast<size_t> (vols_.count ()));
    int64_t newTotal = 0;
    int64_t newProbed = 0;
    bool needPass0 = false;

    for (int vi = 0; vi < vols_.count (); vi++)
      {
	const Volume &v = vols_.at (vi);
	const INT16 vid = v.volId ();
	liveIds.insert (vid);
	ScanCursor &c0 = scanPosByVol_[vid];
	if (c0.volInstanceId != v.instanceId ())
	  {
	    c0.volInstanceId = v.instanceId ();
	    c0.pos = 0;
	  }
	if (c0.pos > v.nSectTotal ())
	  {
	    c0.pos = v.nSectTotal ();
	  }
	if (c0.pos < v.nSectTotal ())
	  {
	    needPass0 = true;
	  }
	ScanCursor &c1 = pass1PosByVol_[vid];
	if (c1.volInstanceId != v.instanceId ())
	  {
	    c1.volInstanceId = v.instanceId ();
	    c1.pos = 0;
	  }
	if (c1.pos > v.nSectTotal ())
	  {
	    c1.pos = v.nSectTotal ();
	  }
	const auto &stab = v.read ().stab;
	for (DKNSECTS s = 0; s < v.nSectTotal (); s++)
	  {
	    if (stab[static_cast<size_t> (s)])
	      {
		newTotal++;
		if (s < c0.pos)
		  {
		    newProbed++;
		  }
	      }
	  }
      }

    for (auto it = scanPosByVol_.begin (); it != scanPosByVol_.end ();)
      {
	it = liveIds.count (it->first) ? std::next (it) : scanPosByVol_.erase (it);
      }
    for (auto it = pass1PosByVol_.begin (); it != pass1PosByVol_.end ();)
      {
	it = liveIds.count (it->first) ? std::next (it) : pass1PosByVol_.erase (it);
      }

    scanTotal_.store (newTotal, std::memory_order_relaxed);
    scanProbed_.store (newProbed, std::memory_order_relaxed);
    if (pass1Active_ && needPass0)
      {
	pass1Active_ = false;
      }
    hasPrevRefreshSnap_ = false;
    invalidateTrackerCache ();
    scanSliceGen_.fetch_add (1, std::memory_order_release);
  }

  int FileDiscovery::scanOrder (int oi) const noexcept
  {
    int pref = scanPref_.load (std::memory_order_relaxed);
    if (pref < 0 || pref >= vols_.count ())
      {
	pref = 0;	/* the list can be shorter than when the viewer set it */
      }
    if (oi == 0)
      {
	return pref;
      }
    int lo = 0;
    int hi = vols_.count () - 1;
    bool fromLo = true;
    while (lo <= hi)
      {
	const int v = fromLo ? lo++ : hi--;
	fromLo = !fromLo;
	if (v == pref)
	  {
	    continue;
	  }
	if (--oi == 0)
	  {
	    return v;
	  }
      }
    return pref;
  }

  void FileDiscovery::abortScan () noexcept
  {
    pass1Active_ = false;
    hasPrevRefreshSnap_ = false;
    prevVolSig_.clear ();
    scanActive_.store (false, std::memory_order_release);
    scanSliceGen_.fetch_add (1, std::memory_order_release);
  }

  /* What one stepProgressive () call may use. */
  struct FileDiscovery::Slice
  {
    long budget = 0;			/* first pass: pages, second pass: sectors */
    bool userIdle = false;
    bool workerThreadsActive = false;
    bool ioBusy = false;
    IoThrottle *throttle = nullptr;
    struct timespec t0{};
    std::vector<char> iopage;
  };

  /* The tracker, and the TDE sample that needs it. false when stopped. */
  bool FileDiscovery::startProgressive ()
  {
    trackerDoneInProgressive_ = true;
    discoverTracker ();
    if (isStopped ())
      {
	return false;
      }
    if (trackerState () == 1)
      {
	for (int vi = 0; vi < vols_.count (); vi++)
	  {
	    if (isStopped ())
	      {
		return false;
	      }
	    sampleTde (vols_.at (vi));
	  }
      }
    return true;
  }

  /* First page of every unowned sector. false when stopped. */
  bool FileDiscovery::probeFirstPages (Slice &sl)
  {
    for (int oi = 0; oi < vols_.count () && sl.budget > 0; oi++)
      {
	const int vi = scanOrder (oi);
	if (vi < 0 || vi >= vols_.count ())
	  {
	    continue;
	  }
	Volume &vol = vols_.at (vi);
	ScanCursor &cur0 = scanPosByVol_[vol.volId ()];
	cur0.volInstanceId = vol.instanceId ();
	DKNSECTS &pos = cur0.pos;
	if (pos >= vol.nSectTotal ())
	  {
	    continue;
	  }
	const auto &w = vol.write ();
	const bool canFadvise = vol.mincoreTrusted ();
	ColdPrefetch cold (vol, canFadvise, static_cast<size_t> (vol.ioPageSize ()));
	askFirstPages (vol, pos, (sl.ioBusy || !canFadvise) ? 0L : std::min (sl.budget, 32L), cold);

	while (pos < vol.nSectTotal () && sl.budget > 0)
	  {
	    if (isStopped ())
	      {
		return false;
	      }
	    const DKNSECTS s = pos++;
	    if (!w.stab[static_cast<size_t> (s)])
	      {
		continue;
	      }
	    if (w.owner[static_cast<size_t> (s)] >= 0)
	      {
		scanProbed_.fetch_add (1, std::memory_order_relaxed);
		continue;
	      }
	    sl.budget--;
	    const int64_t probed = scanProbed_.fetch_add (1, std::memory_order_relaxed) + 1;
	    probeSectors_.fetch_add (1, std::memory_order_relaxed);
	    cold.beforeRead (s);
	    probeSector (vol, s, sl.iopage.data (), 1, sl.throttle);
	    cold.afterRead (s);

	    const int64_t checkMask = (!sl.userIdle || sl.ioBusy) ? 0x07 : 0x3F;
	    if ((probed & checkMask) == 0
		&& (elapsedMs (sl.t0) > (sl.userIdle ? 300 : 50) || (!sl.workerThreadsActive && inputWaiting ())))
	      {
		sl.budget = 0;
		break;
	      }
	  }
      }
    return true;
  }

  /* After a slice of the first pass. true when the scan is complete. */
  bool FileDiscovery::endFirstPass (const Slice &sl)
  {
    if (!sl.workerThreadsActive)
      {
	publishScanSlice ();
      }
    publishDupStats ();
    for (int oi = 0; oi < vols_.count (); oi++)
      {
	const Volume &v = vols_.at (oi);
	if (scanPosByVol_[v.volId ()].pos < v.nSectTotal ())
	  {
	    return false;
	  }
      }

    if (trackerState () != 1)
      {
	for (int vi = 0; vi < vols_.count (); vi++)
	  {
	    sampleTde (vols_.at (vi));
	  }
      }

    const long left = countUnownedSectors ();
    sweepLeft_.store ((!fullSweep_ && left > kAutoSweepMax) ? left : 0, std::memory_order_relaxed);
    if (left > 0 && (fullSweep_ || left <= kAutoSweepMax))
      {
	pass1Active_ = true;
	pass1PosByVol_.clear ();
	for (int vi = 0; vi < vols_.count (); vi++)
	  {
	    const Volume &v1 = vols_.at (vi);
	    pass1PosByVol_[v1.volId ()] = ScanCursor{v1.instanceId (), 0};
	  }
	if (!sl.workerThreadsActive)
	  {
	    publishScanSlice ();
	  }
	return false;
      }

    if (!sl.workerThreadsActive)
      {
	finishScan ();
      }
    return true;
  }

  /* Every page of the sectors the first pass left without an owner. false when stopped. */
  bool FileDiscovery::sweepUnownedSectors (Slice &sl)
  {
    const long limMs = sl.workerThreadsActive ? (sl.userIdle ? 300 : 50) : (sl.userIdle ? 80 : 12);

    for (int oi = 0; oi < vols_.count () && sl.budget > 0; oi++)
      {
	const int vi = scanOrder (oi);
	if (vi < 0 || vi >= vols_.count ())
	  {
	    continue;
	  }
	Volume &vol = vols_.at (vi);
	ScanCursor &cur1 = pass1PosByVol_[vol.volId ()];
	cur1.volInstanceId = vol.instanceId ();
	DKNSECTS &pos = cur1.pos;
	if (pos >= vol.nSectTotal ())
	  {
	    continue;
	  }
	const auto &w = vol.write ();
	const bool canFadvise = vol.mincoreTrusted ();
	ColdPrefetch cold (vol, canFadvise,
			   static_cast<size_t> (kSectNPages) * static_cast<size_t> (vol.ioPageSize ()));
	askSectors (vol, pos, (sl.ioBusy || !canFadvise) ? 0L : std::min (sl.budget, 2L), cold);

	while (pos < vol.nSectTotal () && sl.budget > 0)
	  {
	    if (isStopped ())
	      {
		return false;
	      }
	    const DKNSECTS s = pos++;
	    if (!w.stab[static_cast<size_t> (s)] || w.owner[static_cast<size_t> (s)] >= 0)
	      {
		continue;
	      }
	    sl.budget--;
	    cold.beforeRead (s);
	    probeSector (vol, s, sl.iopage.data (), kSectNPages, sl.throttle);
	    cold.afterRead (s);

	    if (elapsedMs (sl.t0) >= limMs || (!sl.workerThreadsActive && inputWaiting ()))
	      {
		sl.budget = 0;
		break;
	      }
	  }
      }
    return true;
  }

  /* After a slice of the second pass. true when the scan is complete. */
  bool FileDiscovery::endSweep (const Slice &sl)
  {
    if (!sl.workerThreadsActive)
      {
	publishScanSlice ();
      }
    for (int oi = 0; oi < vols_.count (); oi++)
      {
	const Volume &v = vols_.at (oi);
	if (pass1PosByVol_[v.volId ()].pos < v.nSectTotal ())
	  {
	    return false;
	  }
      }

    pass1Active_ = false;
    publishDupStats ();
    if (!sl.workerThreadsActive)
      {
	finishScan ();
      }
    return true;
  }

  bool FileDiscovery::stepProgressive (long budget, bool userIdle, bool workerThreadsActive, bool ioBusy,
				       IoThrottle *throttle)
  {
    if (!isScanActive () || isStopped ())
      {
	return false;
      }

    /* Run tracker + TDE sample lazily on the first background slice (respecting hold). */
    if (!trackerDoneInProgressive_ && !startProgressive ())
      {
	return false;
      }

    Slice sl;
    sl.budget = budget;
    sl.userIdle = userIdle;
    sl.workerThreadsActive = workerThreadsActive;
    sl.ioBusy = ioBusy;
    sl.throttle = throttle;
    clock_gettime (CLOCK_MONOTONIC, &sl.t0);
    sl.iopage.resize (static_cast<size_t> (vols_.maxIoPageSize ()));
    if (!pass1Active_)
      {
	if (!probeFirstPages (sl))
	  {
	    publishDupStats ();
	    return false;
	  }
	return endFirstPass (sl);
      }

    /* Pass 1: incremental multi-page sector sweep gated by budget, hold_, and io_.isBusy(). */
    sl.budget = std::max<long> (1, budget / kSectNPages);
    if (!sweepUnownedSectors (sl))
      {
	publishDupStats ();
	return false;
      }
    return endSweep (sl);
  }

  /* What one refresh has found so far. */
  struct FileDiscovery::RefreshPass
  {
    int okCount = 0;			/* volumes whose sector table is usable or left as it was */
    bool anyIoErr = false;
    bool anySkipped = false;
    INT16 ioFailVol = -1;
    int ioFailErrno = 0;
    std::vector<char> iopage;
    int existingCount = 0;		/* files known before the tracker was read again */
    bool trackerFailed = false;
    /* Files that lost their sectors, by index: the skipped volumes are swept once for all of them
     * before the delta probe (O(D + S_skip) instead of O(D * S_skip)). */
    std::vector<uint8_t> clearedOwners;
    bool anyCleared = false;
    std::vector<int> skippedHdrFiles;	/* live files whose header volume was skipped */
  };

  /* Sector tables of all volumes. false when stopped or out of memory. */
  bool FileDiscovery::refreshVolumeTables (RefreshPass &rp)
  {
    for (int vi = 0; vi < vols_.count (); vi++)
      {
	if (isStopped ())
	  {
	    return false;
	  }
	Volume &vol = vols_.at (vi);
	vol.setRefreshSkipped (false);
	bool oom = false;
	(void) vol.refreshHeaderForWrite (&oom);
	if (oom)
	  {
	    return false;
	  }
	if (vol.stabOutOfRange ())
	  {
	    vol.preserveReadIntoWrite ();
	    vol.setRefreshSkipped (true);
	    rp.anySkipped = true;
	    rp.okCount++;
	    continue;
	  }
	errno = 0;
	if (!vol.readSectorTable ())
	  {
	    const int savedErr = errno ? errno : EIO;
	    if (rp.ioFailVol < 0)
	      {
		rp.ioFailVol = vol.volId ();
		rp.ioFailErrno = savedErr;
	      }
	    vol.preserveReadIntoWrite ();
	    vol.setRefreshSkipped (true);
	    rp.anySkipped = true;
	    rp.anyIoErr = true;
	    continue;
	  }
	rp.okCount++;
      }
    return true;
  }

  /* Sector owners start over on volumes that were read; the others only lose files that are gone. */
  void FileDiscovery::resetOwners (const RefreshPass &rp)
  {
    for (int vi = 0; vi < vols_.count (); vi++)
      {
	Volume &vol = vols_.at (vi);
	if (!vol.refreshSkipped ())
	  {
	    vol.write ().resetForRefresh ();
	  }
      }
    if (rp.anySkipped)
      {
	const int curFiles = files_.writeCount ();
	for (int vi = 0; vi < vols_.count (); vi++)
	  {
	    Volume &sv = vols_.at (vi);
	    if (!sv.refreshSkipped ())
	      {
		continue;
	      }
	    auto &w = sv.write ();
	    const DKNSECTS ns = sv.writeNSectTotal ();
	    for (DKNSECTS s = 0; s < ns; s++)
	      {
		const int ow = w.owner[static_cast<size_t> (s)];
		if (ow >= 0 && (ow >= curFiles || files_.writeAt (ow).isTombstone ()))
		  {
		    releaseSector (w, static_cast<size_t> (s));
		  }
	      }
	  }
      }
  }

  void FileDiscovery::publishTrackerBack ()
  {
    if (trackerBack_)
      {
	trackerBack_ = false;
	trackerWhy_.clear ();
	filesTracked_.store (countTracked (files_), std::memory_order_relaxed);
	trackerState_.store (1, std::memory_order_release);
      }
  }

  /* false when stopped. */
  bool FileDiscovery::refreshTracker (RefreshPass &rp)
  {
    if (trackerState () == 1)
      {
	std::string why;
	const int reg = walkTracker (trackerFirst_, why);
	if (reg < 0 && isStopped ())
	  {
	    return false;
	  }
	rp.trackerFailed = (reg < 0);
	if (reg > 0)
	  {
	    rfWalked_ += reg;
	  }
      }
    else if (!noTracker_ && trackerState () == -1)
      {
	VPID retryFirst{-1, -1};
	std::string why;
	int reg = 0;
	if (locateTracker (retryFirst, why) && (reg = walkTracker (retryFirst, why)) >= 0)
	  {
	    if (reg > 0)
	      {
		rfWalked_ += reg;
	      }
	    trackerFirst_ = retryFirst;
	    trackerBack_ = true;
	  }
      }
    return true;
  }

  void FileDiscovery::clearSkippedOwners (RefreshPass &rp, int fi)
  {
    if (!rp.anySkipped || fi < 0 || fi >= rp.existingCount)
      {
	return;
      }
    if (rp.clearedOwners.empty ())
      {
	rp.clearedOwners.assign (static_cast<size_t> (rp.existingCount), 0);
      }
    rp.clearedOwners[static_cast<size_t> (fi)] = 1;
    rp.anyCleared = true;
  }

  void FileDiscovery::invalidateFile (RefreshPass &rp, int fi)
  {
    clearSkippedOwners (rp, fi);
    files_.writeInvalidate (fi);
  }

  /* Same rule as a fresh open: a file is listed when the tracker has it or it owns a sector. */
  bool FileDiscovery::isGone (const FileEntry &f) const noexcept
  {
    return f.sectorsSeen == 0 && f.nSectorTotal > 0 && !(trackerRead () && f.tracked != 0);
  }

  void FileDiscovery::reapplySects (RefreshPass &rp, FileEntry &f, int fi, bool invalidateIfEmpty, bool onlySkippedVols)
  {
    f.allocPages = 0;
    f.sectorsSeen = 0;
    bool staleSect = false;
    for (const auto &sr : f.sects)
      {
	Volume *sv = vols_.findByVolId (sr.volid);
	if (sv == nullptr || sr.sectid < 0 || sr.sectid >= sv->writeNSectTotal ())
	  {
	    staleSect = true;
	    continue;
	  }
	auto &w = sv->write ();
	const size_t sid = static_cast<size_t> (sr.sectid);
	if (sv->refreshSkipped ())
	  {
	    if (w.owner[sid] == fi)
	      {
		f.sectorsSeen++;
		f.allocPages += w.alloc[sid];
	      }
	    continue;
	  }
	if (onlySkippedVols)
	  {
	    continue;
	  }
	if (!w.stab[sid] || (w.owner[sid] >= 0 && w.owner[sid] != fi))
	  {
	    if (!w.stab[sid])
	      {
		recordUnreservedSector (*sv, sr.sectid, fi);
	      }
	    else if (w.owner[sid] >= 0 && w.owner[sid] != fi)
	      {
		recordDupSector (sv->volId (), sr.sectid);
	      }
	    staleSect = true;
	    continue;
	  }
	const int np = __builtin_popcountll (sr.bitmap);
	if (w.owner[sid] != fi)
	  {
	    w.owner[sid] = fi;
	    w.pagebm[sid] = sr.bitmap;
	    w.alloc[sid] = np;
	    f.sectorsSeen++;
	    f.allocPages += np;
	  }
	else
	  {
	    const int prevAlloc = w.alloc[sid];
	    w.pagebm[sid] |= sr.bitmap;
	    const int nextAlloc = __builtin_popcountll (w.pagebm[sid]);
	    w.alloc[sid] = nextAlloc;
	    f.allocPages += (nextAlloc - prevAlloc);
	  }
      }
    if (staleSect)
      {
	f.hdrLsa = 0;
      }
    if (invalidateIfEmpty && isGone (f))
      {
	invalidateFile (rp, fi);
      }
  }

  /* The sector of the header page is free, or belongs to a file the tracker has. */
  bool FileDiscovery::headerSectorLost (const Volume &vol, const FileEntry &f, int fi, bool byTracker) const
  {
    const DKNSECTS hdrSect = f.vfid.fileid / kSectNPages;
    if (hdrSect < 0 || hdrSect >= vol.writeNSectTotal ())
      {
	return false;
      }
    if (!vol.write ().stab[static_cast<size_t> (hdrSect)] && !(trackerRead () && f.tracked != 0))
      {
	return true;
      }
    const int ow = vol.write ().owner[static_cast<size_t> (hdrSect)];
    return byTracker && f.tracked == 0 && ow >= 0 && ow != fi;
  }

  /* Neither the header page nor any page of the sector tables was written since they were read. */
  bool FileDiscovery::headerUnchanged (Volume &vol, const FileEntry &f)
  {
    FILEIO_PAGE_RESERVED pr;
    if (f.sects.empty () || f.hdrLsa == 0
	|| vol.readRaw (&pr, sizeof (pr), static_cast<off_t> (f.vfid.fileid) * vol.ioPageSize ())
	     != static_cast<ssize_t> (sizeof (pr))
	|| pr.pageid != f.vfid.fileid || pr.volid != f.vfid.volid)
      {
	return false;
      }
    uint64_t lsaNow = 0;
    std::memcpy (&lsaNow, &pr.lsa, sizeof (lsaNow));
    return lsaNow == f.hdrLsa && tablePagesUnchanged (f);
  }

  /* The header page holds another file now. false when that file is not valid. */
  bool FileDiscovery::takeNewIdentity (RefreshPass &rp, const Volume &vol, const FILE_HEADER &header, FileEntry &f, int fi)
  {
    const FILE_HEADER *const fhead = &header;
    const INT32 rawType = readRawFileType (*fhead);
    const int ftLimit = fileTypeLimitForFormat (vol.storageFormat ());
    if (rawType < static_cast<INT32> (FILE_TRACKER) || rawType >= static_cast<INT32> (ftLimit)
	|| fhead->n_sector_total <= 0 || fhead->n_page_total < 0)
      {
	invalidateFile (rp, fi);
	return false;
      }
    clearSkippedOwners (rp, fi);
    const bool justTracked
	= (rfTrackerWalked_ && trackerRead () && f.trkSeen == trkGen_ && f.tracked != 0);
    const unsigned char savedTracked = f.tracked;
    const unsigned savedTrkSeen = f.trkSeen;
    f.fillFromHeader (*fhead, vol.storageFormat ());
    const bool badDeletedReuse
	= (justTracked && savedTracked == 2 && f.ftype != FILE_HEAP && f.ftype != FILE_HEAP_REUSE_SLOTS);
    if (justTracked && !badDeletedReuse)
      {
	f.tracked = savedTracked;
	f.trkSeen = savedTrkSeen;
      }
    else
      {
	f.tracked = 0;
	f.trkSeen = 0;
	if (!rfTrackerWalked_ || badDeletedReuse)
	  {
	    invalidateTrackerCache ();
	  }
      }
    return true;
  }

  /* Reads the header page and walks both sector tables again. */
  void FileDiscovery::rereadFile (RefreshPass &rp, Volume &vol, FileEntry &f, int fi)
  {
    if (!vol.readIoPage (f.vfid.fileid, rp.iopage.data ()))
      {
	invalidateFile (rp, fi);
	return;
      }
    const auto *fhead = reinterpret_cast<const FILE_HEADER *> (rp.iopage.data () + userAreaOffset ());
    if (!isPlainTablePage (rp.iopage.data (), f.vfid.fileid, f.vfid.volid) || fhead->self.fileid != f.vfid.fileid
	|| fhead->self.volid != f.vfid.volid)
      {
	invalidateFile (rp, fi);
	return;
      }
    const bool identityChanged = hasNewIdentity (*fhead, f);
    if (identityChanged && !takeNewIdentity (rp, vol, *fhead, f, fi))
      {
	return;
      }
    f.nPageTotal = fhead->n_page_total;
    f.nPageUser = fhead->n_page_user;
    f.nPageFtab = fhead->n_page_ftab;
    f.nPageFree = fhead->n_page_free;
    f.nSectorTotal = fhead->n_sector_total;
    f.allocPages = 0;
    f.sectorsSeen = 0;
    f.sects.clear ();
    f.tablePages.clear ();

    bool complete = true;
    if (fhead->offset_to_partial_ftab >= 0)
      {
	if (!walkExtdata (vol, rp.iopage.data (), fhead->offset_to_partial_ftab, true, fi, identityChanged))
	  {
	    complete = false;
	  }
      }
    if (fhead->offset_to_full_ftab >= 0)
      {
	if (!walkExtdata (vol, rp.iopage.data (), fhead->offset_to_full_ftab, false, fi, identityChanged))
	  {
	    complete = false;
	  }
      }
    /* Only cache the sector list if BOTH tables walked to completion. */
    f.hdrLsa = complete ? LsaUtil::headerLsaForCache (rp.iopage.data ()) : 0;
    rfWalked_++;
    if (!rp.anySkipped && isGone (f))
      {
	invalidateFile (rp, fi);
      }
  }

  void FileDiscovery::refreshFile (RefreshPass &rp, int fi, bool byTracker)
  {
    FileEntry &f = files_.writeAt (fi);
    if (f.isTombstone () || f.refreshedGen == rfEpoch_)
      {
	return;
      }
    Volume *vol = vols_.findByVolId (f.vfid.volid);
    if (vol == nullptr)
      {
	invalidateFile (rp, fi);
	return;
      }
    if (vol->refreshSkipped ())
      {
	reapplySects (rp, f, fi, false, true);
	rp.skippedHdrFiles.push_back (fi);
	rfCached_++;
	return;
      }
    if (headerSectorLost (*vol, f, fi, byTracker))
      {
	invalidateFile (rp, fi);
	return;
      }
    if (headerUnchanged (*vol, f))
      {
	reapplySects (rp, f, fi, true, false);
	rfCached_++;
	return;
      }
    rereadFile (rp, *vol, f, fi);
  }

  /* false when stopped. */
  bool FileDiscovery::refreshFiles (RefreshPass &rp)
  {
    /* Files in the tracker claim their sectors first: a dropped file's header page stays on disk
     * after its sectors went to another file. */
    std::vector<int> order (static_cast<size_t> (rp.existingCount));
    std::iota (order.begin (), order.end (), 0);
    const bool byTracker = trackerRead ();
    if (byTracker)
      {
	const FileRegistry &files = files_;	/* the const accessor does not mark entries dirty */
	std::stable_partition (order.begin (), order.end (), [&files] (int i) { return files.writeAt (i).tracked != 0; });
      }
    for (size_t oi = 0; oi < order.size (); oi++)
      {
	if ((oi & 63) == 0 && isStopped ())
	  {
	    return false;
	  }
	refreshFile (rp, order[oi], byTracker);
      }
    return true;
  }

  /* false when stopped. */
  bool FileDiscovery::sweepClearedOwners (const RefreshPass &rp)
  {
    if (rp.anyCleared)
      {
	for (int vi = 0; vi < vols_.count (); vi++)
	  {
	    Volume &sv = vols_.at (vi);
	    if (!sv.refreshSkipped ())
	      {
		continue;
	      }
	    auto &w = sv.write ();
	    const DKNSECTS ns = sv.writeNSectTotal ();
	    for (DKNSECTS s = 0; s < ns; s++)
	      {
		if ((s & 4095) == 0 && isStopped ())
		  {
		    return false;
		  }
		const int ow = w.owner[static_cast<size_t> (s)];
		if (ow >= 0 && ow < rp.existingCount && rp.clearedOwners[static_cast<size_t> (ow)] != 0)
		  {
		    releaseSector (w, static_cast<size_t> (s));
		  }
	      }
	  }
      }
    return true;
  }

  /* Delta probe: any reserved sector still unowned (new files / new extents). false when stopped. */
  bool FileDiscovery::probeUnowned (RefreshPass &rp)
  {
    for (int vi = 0; vi < vols_.count (); vi++)
      {
	Volume &vol = vols_.at (vi);
	if (vol.refreshSkipped ())
	  {
	    continue;
	  }
	const auto &w = vol.write ();
	for (DKNSECTS sct = 0; sct < vol.writeNSectTotal (); sct++)
	  {
	    if ((sct & 31) == 0 && isStopped ())
	      {
		return false;
	      }
	    if (!w.stab[static_cast<size_t> (sct)] || w.owner[static_cast<size_t> (sct)] >= 0)
	      {
		continue;
	      }
	    probeSector (vol, sct, rp.iopage.data (), 1);
	  }
      }
    return true;
  }

  /* Low-priority fallback for live files whose header volume was refresh-skipped:
   * only claim sectors on readable volumes that remain unowned after live walks and
   * the delta probe, and mark them unverified so UI/JSON distinguish them cleanly. */
  void FileDiscovery::claimFromSkippedHeaders (const RefreshPass &rp)
  {
    for (int fi : rp.skippedHdrFiles)
      {
	FileEntry &f = files_.writeAt (fi);
	if (f.isTombstone ())
	  {
	    continue;
	  }
	for (const auto &sr : f.sects)
	  {
	    Volume *sv = vols_.findByVolId (sr.volid);
	    if (sv == nullptr || sv->refreshSkipped () || sr.sectid < 0 || sr.sectid >= sv->writeNSectTotal ())
	      {
		continue;
	      }
	    auto &w = sv->write ();
	    const size_t sid = static_cast<size_t> (sr.sectid);
	    if (!w.stab[sid] || w.owner[sid] != -1)
	      {
		continue;
	      }
	    const int np = __builtin_popcountll (sr.bitmap);
	    w.owner[sid] = fi;
	    w.pagebm[sid] = sr.bitmap;
	    w.alloc[sid] = np;
	    if (sid < w.ownerUnverified.size ())
	      {
		w.ownerUnverified[sid] = 1;
	      }
	    f.sectorsSeen++;
	    f.allocPages += np;
	  }
      }
  }

  bool FileDiscovery::refresh (bool *ioErrOut, const std::atomic<bool> *stopFlag)
  {
    if (ioErrOut != nullptr)
      {
	*ioErrOut = false;
      }
    const std::atomic<bool> *prevStop = stopFlag_;
    if (stopFlag != nullptr)
      {
	stopFlag_ = stopFlag;
      }
    if (tryGlobalRefreshShortCircuit ())
      {
	return true;
      }
    struct RefreshGuard
    {
      VolumeRepository &vols;
      const std::atomic<bool> *&slot;
      const std::atomic<bool> *prev;
      ~RefreshGuard ()
      {
	for (int i = 0; i < vols.count (); i++)
	  {
	    vols.at (i).setRefreshSkipped (false);
	  }
	slot = prev;
      }
    } guard{vols_, stopFlag_, prevStop};

    writeDupSectorClaims_ = 0;
    writeFirstDupVol_ = -1;
    writeFirstDupSect_ = -1;
    resetUnreservedSectors ();
    RefreshPass rp;
    if (!refreshVolumeTables (rp))
      {
	return false;
      }
    if (rp.anyIoErr && ioErrOut != nullptr)
      {
	*ioErrOut = true;
      }
    if (vols_.count () > 0 && rp.okCount == 0)
      {
	publishIoFail (rp.ioFailVol, rp.ioFailErrno);
	return false;
      }
    resetOwners (rp);

    /* Always allocate iopage buffer (64KB) so the delta probe at the end ALWAYS runs
     * even when 100% of known files hit their LSA cache. */
    rp.iopage.resize (static_cast<size_t> (std::max (64 * 1024, vols_.maxIoPageSize ())));

    rfEpoch_++;
    rfCached_ = 0;
    rfWalked_ = 0;
    rfTrackerWalked_ = false;
    trackerBack_ = false;
    rp.existingCount = files_.writeCount ();
    if (!refreshTracker (rp) || !refreshFiles (rp) || !sweepClearedOwners (rp))
      {
	return false;
      }
    if (trackerState () == 1)
      {
	filesTracked_.store (countTracked (files_), std::memory_order_relaxed);
      }
    if (!probeUnowned (rp))
      {
	return false;
      }
    claimFromSkippedHeaders (rp);
    publishDupStats ();
    publishIoFail (rp.ioFailVol, rp.ioFailErrno);
    captureRefreshSnap (rp.anySkipped || rp.anyIoErr || rp.trackerFailed);
    if (!files_.isShadowActive ())
      {
	publishTrackerBack ();
      }
    return true;
  }
} // namespace cub_volmap
