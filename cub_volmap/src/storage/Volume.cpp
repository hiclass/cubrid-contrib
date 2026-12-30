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

#include "storage/Volume.hpp"
#include "storage/FdCache.hpp"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <new>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace cub_volmap
{
  void SectorBuffers::allocate (size_t nsect)
  {
    std::vector<unsigned char> nextStab (nsect, 0);
    std::vector<int> nextOwner (nsect, -1);
    std::vector<int> nextAlloc (nsect, 0);
    std::vector<uint64_t> nextPagebm (nsect, 0);
    std::vector<unsigned char> nextOwnerUnverified (nsect, 0);
    stab.swap (nextStab);
    owner.swap (nextOwner);
    alloc.swap (nextAlloc);
    pagebm.swap (nextPagebm);
    ownerUnverified.swap (nextOwnerUnverified);
  }

  void SectorBuffers::grow (size_t nsect)
  {
    if (stab.size () < nsect || owner.size () < nsect || alloc.size () < nsect || pagebm.size () < nsect
	|| ownerUnverified.size () < nsect)
      {
	stab.reserve (nsect);
	owner.reserve (nsect);
	alloc.reserve (nsect);
	pagebm.reserve (nsect);
	ownerUnverified.reserve (nsect);
	if (stab.size () < nsect)
	  {
	    stab.resize (nsect, 0);
	  }
	if (owner.size () < nsect)
	  {
	    owner.resize (nsect, -1);
	  }
	if (alloc.size () < nsect)
	  {
	    alloc.resize (nsect, 0);
	  }
	if (pagebm.size () < nsect)
	  {
	    pagebm.resize (nsect, 0);
	  }
	if (ownerUnverified.size () < nsect)
	  {
	    ownerUnverified.resize (nsect, 0);
	  }
      }
  }

  void SectorBuffers::resetForRefresh ()
  {
    std::fill (owner.begin (), owner.end (), -1);
    std::fill (alloc.begin (), alloc.end (), 0);
    std::fill (pagebm.begin (), pagebm.end (), 0);
    std::fill (ownerUnverified.begin (), ownerUnverified.end (), 0);
  }

  void SectorBuffers::swap (SectorBuffers &other) noexcept
  {
    stab.swap (other.stab);
    owner.swap (other.owner);
    alloc.swap (other.alloc);
    pagebm.swap (other.pagebm);
    ownerUnverified.swap (other.ownerUnverified);
  }

  Volume::Volume (std::string path, FdCache &fdCache)
    : path_ (std::move (path)), fdCache_ (fdCache)
  {
    static std::atomic<uint64_t> nextInstanceId{1};
    instanceId_ = nextInstanceId.fetch_add (1, std::memory_order_relaxed);
  }

  Volume::~Volume ()
  {
    fdCache_.release (*this);
  }

  int Volume::fd ()
  {
    return fdCache_.acquire (*this);
  }

  bool Volume::readIoPage (PAGEID pageid, char *buf)
  {
    if (pageid < 0)
      {
	return false;
      }
    return fdCache_.preadVolume (*this, buf, static_cast<size_t> (iopagesize_),
				 static_cast<off_t> (pageid) * iopagesize_) == iopagesize_;
  }

  ssize_t Volume::readRaw (void *buf, size_t len, off_t offset)
  {
    return fdCache_.preadVolume (*this, buf, len, offset);
  }

  bool Volume::readSectorTable ()
  {
    const DKNSECTS nsect = writeNSectTotal ();
    const DKNPAGES stabNPages = (write_ == &shadow_) ? writeStabNPages_ : stabNPages_;
    const PAGEID stabFirst = (write_ == &shadow_) ? writeStabFirst_ : stabFirst_;
    auto restoreShadowOnFail = [&] () {
      if (write_ == &shadow_ && !read_.stab.empty ())
	{
	  const size_t ncopy = std::min (read_.stab.size (), write_->stab.size ());
	  std::copy_n (read_.stab.begin (), ncopy, write_->stab.begin ());
	  if (write_->stab.size () > ncopy)
	    {
	      std::fill (write_->stab.begin () + static_cast<ptrdiff_t> (ncopy), write_->stab.end (), 0);
	    }
	}
    };
    if (stabOutOfRange_ || stabNPages <= 0 || nsect <= 0)
      {
	restoreShadowOnFail ();
	return false;
      }
    const int prv = userAreaOffset ();
    const int byteEnd = std::min (prv + userSize_, static_cast<int> (iopagesize_));
    if (byteEnd <= prv)
      {
	restoreShadowOnFail ();
	return false;
      }
    const uint64_t bitsPerPage = static_cast<uint64_t> (byteEnd - prv) * static_cast<uint64_t> (CHAR_BIT);
    const uint64_t neededPages = (static_cast<uint64_t> (nsect) + bitsPerPage - 1) / bitsPerPage;
    if (static_cast<uint64_t> (stabNPages) < neededPages)
      {
	restoreShadowOnFail ();
	return false;
      }
    std::vector<char> iopage (static_cast<size_t> (iopagesize_));
    std::vector<unsigned char> tmpStab (static_cast<size_t> (nsect), 0);
    DKNSECTS sect = 0;

    for (DKNPAGES i = 0; i < stabNPages && sect < nsect; i++)
      {
	const long pid = static_cast<long> (stabFirst) + i;
	if (pid < 0 || pid > INT32_MAX || !readIoPage (static_cast<PAGEID> (pid), iopage.data ()))
	  {
	    restoreShadowOnFail ();
	    return false;
	  }
	for (int b = prv; b < byteEnd && sect < nsect; b++)
	  {
	    const unsigned char byte = static_cast<unsigned char> (iopage[static_cast<size_t> (b)]);
	    for (int k = 0; k < CHAR_BIT && sect < nsect; k++, sect++)
	      {
		tmpStab[static_cast<size_t> (sect)] = (byte >> k) & 1;
	      }
	  }
      }
    if (sect < nsect)
      {
	restoreShadowOnFail ();
	return false;
      }
    write_->stab.swap (tmpStab);
    return true;
  }

  bool Volume::refreshHeaderForWrite (bool *oomOut)
  {
    if (oomOut != nullptr)
      {
	*oomOut = false;
      }
    if (unsupportedVersion_ || iopagesize_ < 4096)
      {
	return false;
      }
    std::vector<char> iopage (static_cast<size_t> (iopagesize_));
    if (!readIoPage (0, iopage.data ()))
      {
	return false;
      }
    const auto *vhdr = reinterpret_cast<const DISK_VOLUME_HEADER *> (iopage.data () + userAreaOffset ());
    if (std::strncmp (vhdr->magic, CUBRID_MAGIC_DATABASE_VOLUME, std::strlen (CUBRID_MAGIC_DATABASE_VOLUME)) != 0
	|| vhdr->volid != volid_ || vhdr->iopagesize != iopagesize_ || vhdr->sect_npgs != kSectNPages
	|| vhdr->stab_npages <= 0 || vhdr->stab_first_page != kStabFirstPage || vhdr->nsect_total <= writeNSectTotal ()
	|| vhdr->nsect_total > INT32_MAX / kSectNPages)
      {
	return false;
      }

    const int prv = userAreaOffset ();
    const int byteEnd = std::min (prv + userSize_, static_cast<int> (iopagesize_));
    if (byteEnd <= prv)
      {
	return false;
      }
    const uint64_t bitsPerPage = static_cast<uint64_t> (byteEnd - prv) * static_cast<uint64_t> (CHAR_BIT);
    const uint64_t neededPages = (static_cast<uint64_t> (vhdr->nsect_total) + bitsPerPage - 1) / bitsPerPage;
    if (static_cast<uint64_t> (vhdr->stab_npages) < neededPages)
      {
	return false;
      }

    struct stat st;
    const int curFd = rawFd ();
    if ((curFd >= 0 ? fstat (curFd, &st) : stat (path_.c_str (), &st)) == 0 && S_ISREG (st.st_mode))
      {
	const uint64_t sectBytes = static_cast<uint64_t> (kSectNPages) * static_cast<uint64_t> (iopagesize_);
	const uint64_t maxSects = (st.st_size > 0 && sectBytes > 0)
				    ? (static_cast<uint64_t> (st.st_size) / sectBytes + 1) : 0;
	if (static_cast<uint64_t> (vhdr->nsect_total) > maxSects)
	  {
	    return false;
	  }
      }

    try
      {
	write_->grow (static_cast<size_t> (vhdr->nsect_total));
	tdeBm_.resize (static_cast<size_t> (vhdr->nsect_total), 0);
      }
    catch (const std::bad_alloc &)
      {
	if (oomOut != nullptr)
	  {
	    *oomOut = true;
	  }
	return false;
      }

    writeNsectTotal_ = vhdr->nsect_total;
    writeStabNPages_ = vhdr->stab_npages;
    writeStabFirst_ = vhdr->stab_first_page;

    if (write_ == &read_)
      {
	nsectTotal_ = writeNsectTotal_;
	stabNPages_ = writeStabNPages_;
	stabFirst_ = writeStabFirst_;
	const size_t wantPages = static_cast<size_t> (totalPages ());
	if (residency_.available () && residency_.pageCount != wantPages)
	  {
	    residency_.clear ();
	  }
	if (bufmap_.available () && bufmap_.bufpg.size () != wantPages)
	  {
	    bufmap_.bufpg.clear ();
	    bufmap_.bufPrefix.clear ();
	    bufmap_.dirtyPrefix.clear ();
	    bufmap_.total = 0;
	    bufmap_.dirty = 0;
	    bufmap_.flushing = 0;
	    bufmap_.freed = 0;
	  }
      }
    return true;
  }

  namespace
  {
    bool isValidSysLastPage (PAGEID sysLastPage, DKNSECTS nsect, PAGEID stabFirst, DKNPAGES stabNPages)
    {
      const int64_t totalPages = static_cast<int64_t> (nsect) * kSectNPages;
      const int64_t stabEnd = static_cast<int64_t> (stabFirst) + static_cast<int64_t> (stabNPages) - 1;
      const int64_t sysLast = static_cast<int64_t> (sysLastPage);
      return sysLast >= 0 && sysLast >= stabEnd && sysLast < totalPages
	     && (sysLast / kSectNPages) == (stabEnd / kSectNPages);
    }

    /* Self-check of the header of a supported version. */
    bool checkHeader (const DISK_VOLUME_HEADER *vhdr, bool versionKnown, OpenError &errOut)
    {
      const int pgSz = static_cast<int> (vhdr->iopagesize);
      const bool badPageSize = (pgSz < 4096 || pgSz > 65536 || (pgSz & (pgSz - 1)) != 0);
      const bool badBasic = (vhdr->sect_npgs != kSectNPages || badPageSize || vhdr->nsect_total <= 0
			     || vhdr->nsect_total > INT32_MAX / kSectNPages || vhdr->stab_npages <= 0
			     || vhdr->volid < 0 || vhdr->volid > kMaxVolId);
      const bool badStabFirst = !badBasic && vhdr->stab_first_page != kStabFirstPage;
      bool badSysLast = false;
      if (!badBasic && !badStabFirst)
	{
	  badSysLast = !isValidSysLastPage (vhdr->sys_lastpage, vhdr->nsect_total, vhdr->stab_first_page,
					    vhdr->stab_npages);
	}
      if (badBasic || badStabFirst || badSysLast)
	{
	  char buf[200];
	  if (badStabFirst)
	    {
	      std::snprintf (buf, sizeof (buf), "header self-check failed (invalid stab_first_page=%d)",
			     static_cast<int> (vhdr->stab_first_page));
	      errOut.cause = !versionKnown ? SkipCause::Unrecognized : SkipCause::Damaged;
	    }
	  else if (badSysLast)
	    {
	      std::snprintf (buf, sizeof (buf), "header self-check failed (invalid sys_lastpage=%d)",
			     static_cast<int> (vhdr->sys_lastpage));
	      errOut.cause = !versionKnown ? SkipCause::Unrecognized : SkipCause::Damaged;
	    }
	  else if (!versionKnown)
	    {
	      std::snprintf (buf, sizeof (buf),
			     "header self-check failed (sect_npgs=%d iopagesize=%d) - unsupported format"
			     " or damaged; the log gives no release to tell which",
			     vhdr->sect_npgs, vhdr->iopagesize);
	      errOut.cause = SkipCause::Unrecognized;
	    }
	  else
	    {
	      std::snprintf (buf, sizeof (buf), "header self-check failed (sect_npgs=%d iopagesize=%d)",
			     vhdr->sect_npgs, vhdr->iopagesize);
	      errOut.cause = SkipCause::Damaged;
	    }
	  errOut.message = buf;
	  return false;
	}
      return true;
    }

    bool fitsFile (const DISK_VOLUME_HEADER *vhdr, const struct stat &st, OpenError &errOut)
    {
      const uint64_t sectBytes = static_cast<uint64_t> (kSectNPages) * static_cast<uint64_t> (vhdr->iopagesize);
      const uint64_t maxSects = (st.st_size > 0 && sectBytes > 0)
				  ? (static_cast<uint64_t> (st.st_size) / sectBytes + 1) : 0;
      if (static_cast<uint64_t> (vhdr->nsect_total) > maxSects)
	{
	  char buf[160];
	  std::snprintf (buf, sizeof (buf), "header nsect_total=%d exceeds file size (%lld bytes)",
			 static_cast<int> (vhdr->nsect_total), static_cast<long long> (st.st_size));
	  errOut.cause = SkipCause::Damaged;
	  errOut.message = buf;
	  return false;
	}
      return true;
    }
  } // namespace

  /* The first bytes of the file and what they are read as. */
  struct Volume::FirstPage
  {
    std::vector<char> iopage;
    size_t got = 0;
    const DISK_VOLUME_HEADER *vhdr = nullptr;
    bool magicAt32 = false;		/* else at offset 16, the 9.x place */
    VersionMatch vm;
    VolumeLayout layout = VolumeLayout::Unknown;
  };

  bool Volume::readFirstPage (FirstPage &fp, OpenError &errOut)
  {
    errno = 0;
    const ssize_t got = readRaw (fp.iopage.data (), fp.iopage.size (), 0);
    if (got < 4096)
      {
	if (got < 0)
	  {
	    const int e = errno;
	    errOut.message = std::string ("cannot open: ") + std::strerror (e ? e : EIO);
	  }
	else
	  {
	    char buf[96];
	    std::snprintf (buf, sizeof (buf), "shorter than one page (%ld bytes)", static_cast<long> (got));
	    errOut.message = buf;
	    errOut.cause = SkipCause::Damaged;
	  }
	return false;
      }
    fp.got = static_cast<size_t> (got);
    fp.vhdr = reinterpret_cast<const DISK_VOLUME_HEADER *> (fp.iopage.data () + userAreaOffset ());
    return true;
  }

  /* Remembers which file this is. false when it cannot be examined. */
  bool Volume::recordFileStat (struct stat &st)
  {
    const int curFd = rawFd ();
    if ((curFd >= 0 ? fstat (curFd, &st) : stat (path_.c_str (), &st)) != 0)
      {
	return false;
      }
    inodeDev_ = st.st_dev;
    inodeNum_ = st.st_ino;
    return true;
  }

  void Volume::takeChainHeader (const FirstPage &fp, bool usable)
  {
    nextVolId_ = -1;
    volFullname_.clear ();
    nextVolFullname_.clear ();
    VolumeChainHeader ch;
    if (usable && VolumeLayoutDetector::parseChainHeader (fp.iopage.data (), fp.got, ch))
      {
	nextVolId_ = ch.nextVolId;
	volFullname_ = std::move (ch.volFullname);
	nextVolFullname_ = std::move (ch.nextVolFullname);
      }
  }

  void Volume::allocateSectorState ()
  {
    read_.allocate (static_cast<size_t> (nsectTotal_));
    tdeBm_.assign (static_cast<size_t> (nsectTotal_), 0);
    write_ = &read_;
    hwmPage_ = -1;
  }

  /* A volume of a supported version: any bad value rejects it. */
  bool Volume::parseSupported (const FirstPage &fp, OpenError &errOut)
  {
    struct stat st{};
    if (!checkHeader (fp.vhdr, !fp.vm.detectedVersion.empty (), errOut)
	|| (recordFileStat (st) && S_ISREG (st.st_mode) && !fitsFile (fp.vhdr, st, errOut)))
      {
	return false;
      }

    unsupportedVersion_ = false;
    stabOutOfRange_ = false;
    purposeUnknown_ = false;
    detectedVersion_.clear ();
    appliedSpec_.clear ();
    volid_ = fp.vhdr->volid;
    iopagesize_ = fp.vhdr->iopagesize;
    userSize_ = VolumeLayoutDetector::userAreaSize (fp.layout, iopagesize_);
    nsectTotal_ = fp.vhdr->nsect_total;
    stabNPages_ = fp.vhdr->stab_npages;
    stabFirst_ = fp.vhdr->stab_first_page;
    writeNsectTotal_ = nsectTotal_;
    writeStabNPages_ = stabNPages_;
    writeStabFirst_ = stabFirst_;
    sysLastPage_ = fp.vhdr->sys_lastpage;
    const INT32 rawPurpose = readRawVolPurpose (reinterpret_cast<const char *> (fp.vhdr));
    purpose_ = (rawPurpose == static_cast<INT32> (DB_TEMPORARY_DATA_PURPOSE))
		 ? DB_TEMPORARY_DATA_PURPOSE : DB_PERMANENT_DATA_PURPOSE;
    storageFormat_ = (fp.layout == VolumeLayout::V114Plus) ? fp.vhdr->storage_format : 0;
    takeChainHeader (fp, true);

    try
      {
	allocateSectorState ();
	if (!readSectorTable ())
	  {
	    errOut.message = "sector table unreadable";
	    errOut.cause = SkipCause::Damaged;
	    return false;
	  }
      }
    catch (const std::bad_alloc &)
      {
	errOut.cause = SkipCause::Unreadable;
	errOut.message = "out of memory";
	return false;
      }
    errOut.message.clear ();
    return true;
  }

  /* Sector count and sector table position, each only as far as the file size allows. true: usable table. */
  bool Volume::takeGeometry (const FirstPage &fp, int64_t fileSize, bool incompatible)
  {
    const uint64_t sectBytes = static_cast<uint64_t> (kSectNPages) * static_cast<uint64_t> (iopagesize_);
    uint64_t fileMaxSects = (sectBytes > 0) ? ((static_cast<uint64_t> (fileSize) + sectBytes - 1) / sectBytes) : 1;
    if (fileMaxSects == 0)
      {
	fileMaxSects = 1;
      }
    const uint64_t maxAllowedSects = static_cast<uint64_t> (INT32_MAX / kSectNPages);
    if (fileMaxSects > maxAllowedSects)
      {
	fileMaxSects = maxAllowedSects;
      }
    const uint64_t filePages = static_cast<uint64_t> (fileSize) / static_cast<uint64_t> (iopagesize_);

    const INT32 rawTypeOor = fp.magicAt32 ? readRawVolType (reinterpret_cast<const char *> (fp.vhdr)) : -1;
    const bool validVolTypeOor = (rawTypeOor >= static_cast<INT32> (DB_PERMANENT_VOLTYPE)
				  && rawTypeOor <= static_cast<INT32> (DB_TEMPORARY_VOLTYPE));

    bool stabTrusted = false;
    if (!incompatible && validVolTypeOor && fp.vhdr->sect_npgs == kSectNPages && fp.vhdr->nsect_total > 0
	&& static_cast<uint64_t> (fp.vhdr->nsect_total) <= fileMaxSects)
      {
	nsectTotal_ = fp.vhdr->nsect_total;
	/* the engine sizes the table for nsect_max, which a volume that can still grow has above nsect_total */
	const bool maxValid = (fp.vhdr->nsect_max >= nsectTotal_ && fp.vhdr->nsect_max <= INT32_MAX / kSectNPages);
	const uint64_t tableSects = static_cast<uint64_t> (maxValid ? fp.vhdr->nsect_max : nsectTotal_);
	const uint64_t maxReasonableStab = (tableSects / (8 * 1024)) + 16;
	if (fp.vhdr->stab_npages > 0 && fp.vhdr->stab_first_page > 0
	    && static_cast<uint64_t> (fp.vhdr->stab_npages) <= maxReasonableStab
	    && static_cast<uint64_t> (fp.vhdr->stab_first_page) + static_cast<uint64_t> (fp.vhdr->stab_npages) <= filePages)
	  {
	    stabNPages_ = fp.vhdr->stab_npages;
	    stabFirst_ = fp.vhdr->stab_first_page;
	    stabTrusted = true;
	  }
      }
    else
      {
	nsectTotal_ = static_cast<DKNSECTS> (fileMaxSects);
      }

    if (!stabTrusted)
      {
	stabNPages_ = 0;
	stabFirst_ = 0;
      }
    return stabTrusted;
  }

  void Volume::takePurpose (const FirstPage &fp, bool incompatible)
  {
    if (incompatible)
      {
	purpose_ = DB_PERMANENT_DATA_PURPOSE;
	purposeUnknown_ = true;
      }
    else
      {
	const INT32 rawPurposeOor = readRawVolPurpose (reinterpret_cast<const char *> (fp.vhdr));
	if (rawPurposeOor == static_cast<INT32> (DB_TEMPORARY_DATA_PURPOSE))
	  {
	    purpose_ = DB_TEMPORARY_DATA_PURPOSE;
	    purposeUnknown_ = false;
	  }
	else if (rawPurposeOor == static_cast<INT32> (DB_PERMANENT_DATA_PURPOSE))
	  {
	    purpose_ = DB_PERMANENT_DATA_PURPOSE;
	    purposeUnknown_ = false;
	  }
	else
	  {
	    purpose_ = DB_PERMANENT_DATA_PURPOSE;
	    purposeUnknown_ = true;
	  }
      }
  }

  /* The page size in the header when it is possible for this file, else a guess. */
  INT16 Volume::plausiblePageSize (const FirstPage &fp, int64_t fileSize)
  {
    INT16 candPgSzRaw = 0;
    if (fp.magicAt32)
      {
	candPgSzRaw = fp.vhdr->iopagesize;
      }
    else
      {
	std::memcpy (&candPgSzRaw, fp.iopage.data () + 16 + offsetof (DISK_VOLUME_HEADER, iopagesize), sizeof (candPgSzRaw));
      }
    const int candPgSz = static_cast<int> (candPgSzRaw);
    const bool validPgSz = (candPgSz >= 4096 && candPgSz <= 65536 && (candPgSz & (candPgSz - 1)) == 0
			    && static_cast<int64_t> (candPgSz) <= fileSize);
    return validPgSz ? static_cast<INT16> (candPgSz) : ((fileSize >= 16384) ? 16384 : 4096);
  }

  /* Out-of-range version: validate every header field against file size and render safely. */
  bool Volume::parseOutOfRange (const FirstPage &fp, int expectedVolId, OpenError &errOut)
  {
    int64_t fileSize = static_cast<int64_t> (fp.got);
    struct stat st{};
    if (recordFileStat (st) && S_ISREG (st.st_mode) && st.st_size > 0)
      {
	fileSize = static_cast<int64_t> (st.st_size);
      }
    iopagesize_ = plausiblePageSize (fp, fileSize);
    const bool headerLayoutIncompatible = (fp.vm.relation == VersionRelation::BelowMin || !fp.magicAt32);
    const bool stabTrusted = takeGeometry (fp, fileSize, headerLayoutIncompatible);

    if (stabTrusted && fp.vhdr->volid >= 0 && fp.vhdr->volid <= kMaxVolId)
      {
	volid_ = fp.vhdr->volid;
      }
    else
      {
	volid_ = (expectedVolId >= 0 && expectedVolId <= kMaxVolId) ? static_cast<INT16> (expectedVolId) : 0;
      }

    const VolumeLayout effLayout = (fp.vm.appliedLayout != VolumeLayout::Unknown) ? fp.vm.appliedLayout : fp.layout;
    userSize_ = VolumeLayoutDetector::userAreaSize (effLayout, iopagesize_);
    writeNsectTotal_ = nsectTotal_;
    writeStabNPages_ = stabNPages_;
    writeStabFirst_ = stabFirst_;
    sysLastPage_ = 0;
    if (stabTrusted)
      {
	const int64_t totalPages = static_cast<int64_t> (nsectTotal_) * kSectNPages;
	const int64_t stabEnd = static_cast<int64_t> (stabFirst_) + static_cast<int64_t> (stabNPages_) - 1;
	sysLastPage_ = isValidSysLastPage (fp.vhdr->sys_lastpage, nsectTotal_, stabFirst_, stabNPages_)
			 ? fp.vhdr->sys_lastpage
			 : ((stabEnd >= 0 && stabEnd < totalPages) ? static_cast<PAGEID> (stabEnd) : 0);
      }
    takePurpose (fp, headerLayoutIncompatible);
    storageFormat_ = (effLayout == VolumeLayout::V114Plus && stabTrusted) ? fp.vhdr->storage_format : 0;

    unsupportedVersion_ = true;
    stabOutOfRange_ = !stabTrusted;
    detectedVersion_ = fp.vm.detectedVersion;
    appliedSpec_ = fp.vm.appliedSpec;
    takeChainHeader (fp, stabTrusted);

    try
      {
	allocateSectorState ();
	if (stabTrusted && !readSectorTable ())
	  {
	    stabOutOfRange_ = true;
	  }
	if (stabOutOfRange_)
	  {
	    /* Probing-only fill; not real reservation state (output layers check stabOutOfRange()). */
	    std::fill (read_.stab.begin (), read_.stab.end (), static_cast<unsigned char> (1));
	  }
      }
    catch (const std::bad_alloc &)
      {
	errOut.cause = SkipCause::Unreadable;
	errOut.message = "out of memory";
	return false;
      }
    errOut.message.clear ();
    return true;
  }

  bool Volume::openAndParse (VolumeLayout layout, const VersionMatch &verMatch, int expectedVolId,
			     OpenError &errOut)
  {
    errOut.cause = SkipCause::Unreadable;
    errOut.message = "out of memory";

    FirstPage fp;
    fp.iopage.resize (64 * 1024);
    if (!readFirstPage (fp, errOut))
      {
	return false;
      }
    const size_t magicLen = std::strlen (CUBRID_MAGIC_DATABASE_VOLUME);
    fp.magicAt32 = (std::strncmp (fp.vhdr->magic, CUBRID_MAGIC_DATABASE_VOLUME, magicLen) == 0);
    const bool magicAt16 = (std::strncmp (fp.iopage.data () + 16, CUBRID_MAGIC_DATABASE_VOLUME, magicLen) == 0);
    fp.layout = layout;
    fp.vm = verMatch;
    if (fp.vm.relation == VersionRelation::Unknown && !fp.magicAt32 && magicAt16)
      {
	fp.vm = VolumeLayoutDetector::makeBelowMinMatch ("9.x");
      }
    const bool outOfRange = (fp.vm.relation != VersionRelation::Unknown && !fp.vm.supported);
    if (!fp.magicAt32 && !(outOfRange && magicAt16))
      {
	errOut.message = "not a CUBRID volume (bad magic)";
	errOut.cause = SkipCause::Damaged;
	return false;
      }
    return outOfRange ? parseOutOfRange (fp, expectedVolId, errOut) : parseSupported (fp, errOut);
  }

  bool Volume::mincoreTrusted ()
  {
    if (geteuid () == 0)
      {
	return true;
      }
    struct stat st;
    const int curFd = rawFd ();
    if ((curFd >= 0 ? fstat (curFd, &st) : stat (path_.c_str (), &st)) == 0 && st.st_uid == geteuid ())
      {
	return true;
      }
    return faccessat (AT_FDCWD, path_.c_str (), W_OK, AT_EACCESS) == 0;
  }

  bool Volume::sampleResidency (ResidencyData &out)
  {
    static constexpr size_t kMincoreChunkSects = 256;
    const size_t nsect = static_cast<size_t> (nsectTotal_);
    const size_t npages = nsect * kSectNPages;
    const size_t sectBytes = static_cast<size_t> (kSectNPages) * static_cast<size_t> (iopagesize_);
    const size_t len = npages * static_cast<size_t> (iopagesize_);
    const long sysPg = sysconf (_SC_PAGESIZE);
    const size_t osPageSz = (sysPg > 0) ? static_cast<size_t> (sysPg) : 4096;
    const int sub = iopagesize_ / 4096;
    const bool packed4 = (sub <= 15);

    if (!mincoreTrusted ())
      {
	out.untrusted = true;
	return false;
      }

    int mapFd = fd ();
    int localFd = -1;
    if (mapFd < 0)
      {
	localFd = open (path_.c_str (), O_RDONLY | O_CLOEXEC);
	mapFd = localFd;
      }
    if (mapFd < 0)
      {
	return false;
      }

    void *base = MAP_FAILED;
    size_t mappedLen = 0;
    try
      {
	const size_t resBytes = packed4 ? ((npages + 1) / 2) : npages;
	out.respg.assign (resBytes, 0);
	out.resSectPrefix.assign (nsect + 1, 0);
	out.pageCount = npages;
	out.packed4 = packed4;
	out.resTotal = 0;
	out.untrusted = false;

	std::vector<unsigned char> vec;
	for (size_t s0 = 0; s0 < nsect; s0 += kMincoreChunkSects)
	  {
	    const size_t chunkSects = std::min (kMincoreChunkSects, nsect - s0);
	    const size_t chunkOff = s0 * sectBytes;
	    const size_t chunkLen = chunkSects * sectBytes;
	    if (chunkOff >= len || chunkLen == 0)
	      {
		break;
	      }
	    const size_t chunkOsPages = (chunkLen + osPageSz - 1) / osPageSz;
	    base = mmap (nullptr, chunkLen, PROT_READ, MAP_SHARED, mapFd, static_cast<off_t> (chunkOff));
	    if (base == MAP_FAILED)
	      {
		if (localFd >= 0)
		  {
		    close (localFd);
		  }
		out = ResidencyData{};
		return false;
	      }
	    mappedLen = chunkLen;
	    vec.resize (chunkOsPages);
	    if (mincore (base, chunkLen, vec.data ()) != 0)
	      {
		munmap (base, mappedLen);
		base = MAP_FAILED;
		if (localFd >= 0)
		  {
		    close (localFd);
		  }
		out = ResidencyData{};
		return false;
	      }
	    munmap (base, mappedLen);
	    base = MAP_FAILED;
	    mappedLen = 0;

	    for (size_t cs = 0; cs < chunkSects; cs++)
	      {
		const size_t sec = s0 + cs;
		uint64_t sectSum = 0;
		for (int ip = 0; ip < kSectNPages; ip++)
		  {
		    const size_t p = sec * static_cast<size_t> (kSectNPages) + static_cast<size_t> (ip);
		    const size_t relOff = (cs * static_cast<size_t> (kSectNPages) + static_cast<size_t> (ip))
					  * static_cast<size_t> (iopagesize_);
		    int cnt = 0;
		    for (int i = 0; i < sub; i++)
		      {
			const size_t idx = (relOff + static_cast<size_t> (i) * 4096) / osPageSz;
			cnt += vec[idx] & 1;
		      }
		    if (packed4)
		      {
			if ((p & 1) == 0)
			  {
			    out.respg[p >> 1] = static_cast<unsigned char> (cnt & 0x0F);
			  }
			else
			  {
			    out.respg[p >> 1] |= static_cast<unsigned char> ((cnt & 0x0F) << 4);
			  }
		      }
		    else
		      {
			out.respg[p] = static_cast<unsigned char> (cnt);
		      }
		    sectSum += static_cast<uint64_t> (cnt);
		  }
		out.resTotal += static_cast<long> (sectSum);
		out.resSectPrefix[sec + 1] = out.resSectPrefix[sec] + sectSum;
	      }
	  }
	if (localFd >= 0)
	  {
	    close (localFd);
	  }
      }
    catch (const std::bad_alloc &)
      {
	if (base != MAP_FAILED)
	  {
	    munmap (base, mappedLen);
	  }
	if (localFd >= 0)
	  {
	    close (localFd);
	  }
	out = ResidencyData{};
	return false;
      }
    return true;
  }

  void Volume::commitResidency (ResidencyData &&in) noexcept
  {
    residency_ = std::move (in);
    residencyGen_++;
  }

  bool Volume::readResidency ()
  {
    if (residency_.untrusted)
      {
	return false;
      }
    ResidencyData next;
    const bool ok = sampleResidency (next);
    if (ok || next.untrusted)
      {
	commitResidency (std::move (next));
      }
    return ok;
  }

  bool Volume::prepareShadowBuffers (bool &newlyCreated)
  {
    newlyCreated = false;
    if (shadow_.empty () || shadow_.stab.size () != static_cast<size_t> (nsectTotal_))
      {
	try
	  {
	    shadow_.allocate (static_cast<size_t> (nsectTotal_));
	  }
	catch (...)
	  {
	    return false;
	  }
	newlyCreated = true;
      }
    writeNsectTotal_ = nsectTotal_;
    writeStabNPages_ = stabNPages_;
    writeStabFirst_ = stabFirst_;
    write_ = &shadow_;
    return true;
  }

  bool Volume::prepareProgressiveShadow ()
  {
    if (write_ == &shadow_ && shadow_.stab.size () == static_cast<size_t> (nsectTotal_))
      {
	return true;
      }
    try
      {
	shadow_.stab = read_.stab;
	shadow_.owner = read_.owner;
	shadow_.alloc = read_.alloc;
	shadow_.pagebm = read_.pagebm;
	shadow_.ownerUnverified = read_.ownerUnverified;
      }
    catch (const std::bad_alloc &)
      {
	return false;
      }
    writeNsectTotal_ = nsectTotal_;
    writeStabNPages_ = stabNPages_;
    writeStabFirst_ = stabFirst_;
    write_ = &shadow_;
    return true;
  }

  void Volume::preserveReadIntoWrite () noexcept
  {
    if (write_ != &shadow_)
      {
	return;
      }
    const size_t nread = read_.stab.size ();
    if (shadow_.stab.size () > nread)
      {
	shadow_.stab.resize (nread);
	shadow_.owner.resize (nread);
	shadow_.alloc.resize (nread);
	shadow_.pagebm.resize (nread);
	shadow_.ownerUnverified.resize (nread);
      }
    const size_t ncopy = std::min (nread, shadow_.stab.size ());
    std::copy_n (read_.stab.begin (), ncopy, shadow_.stab.begin ());
    std::copy_n (read_.owner.begin (), ncopy, shadow_.owner.begin ());
    std::copy_n (read_.alloc.begin (), ncopy, shadow_.alloc.begin ());
    std::copy_n (read_.pagebm.begin (), ncopy, shadow_.pagebm.begin ());
    std::copy_n (read_.ownerUnverified.begin (), ncopy, shadow_.ownerUnverified.begin ());
    if (shadow_.stab.size () > ncopy)
      {
	std::fill (shadow_.stab.begin () + static_cast<ptrdiff_t> (ncopy), shadow_.stab.end (), 0);
	std::fill (shadow_.owner.begin () + static_cast<ptrdiff_t> (ncopy), shadow_.owner.end (), -1);
	std::fill (shadow_.alloc.begin () + static_cast<ptrdiff_t> (ncopy), shadow_.alloc.end (), 0);
	std::fill (shadow_.pagebm.begin () + static_cast<ptrdiff_t> (ncopy), shadow_.pagebm.end (), 0);
	std::fill (shadow_.ownerUnverified.begin () + static_cast<ptrdiff_t> (ncopy), shadow_.ownerUnverified.end (), 0);
      }
    writeNsectTotal_ = nsectTotal_;
    writeStabNPages_ = stabNPages_;
    writeStabFirst_ = stabFirst_;
  }

  void Volume::copyShadowToRead () noexcept
  {
    if (write_ != &shadow_ || shadow_.stab.size () != read_.stab.size ())
      {
	return;
      }
    std::copy (shadow_.owner.begin (), shadow_.owner.end (), read_.owner.begin ());
    std::copy (shadow_.alloc.begin (), shadow_.alloc.end (), read_.alloc.begin ());
    std::copy (shadow_.pagebm.begin (), shadow_.pagebm.end (), read_.pagebm.begin ());
    std::copy (shadow_.ownerUnverified.begin (), shadow_.ownerUnverified.end (), read_.ownerUnverified.begin ());
  }

  void Volume::commitShadowBuffers () noexcept
  {
    if (write_ != &shadow_)
      {
	return;
      }
    read_.swap (shadow_);
    if (writeNsectTotal_ != nsectTotal_)
      {
	nsectTotal_ = writeNsectTotal_;
	stabNPages_ = writeStabNPages_;
	stabFirst_ = writeStabFirst_;
	const size_t wantPages = static_cast<size_t> (totalPages ());
	if (residency_.available () && residency_.pageCount != wantPages)
	  {
	    residency_.clear ();
	  }
	if (bufmap_.available () && bufmap_.bufpg.size () != wantPages)
	  {
	    bufmap_.bufpg.clear ();
	    bufmap_.bufPrefix.clear ();
	    bufmap_.dirtyPrefix.clear ();
	    bufmap_.total = 0;
	    bufmap_.dirty = 0;
	    bufmap_.flushing = 0;
	    bufmap_.freed = 0;
	  }
      }
    write_ = &read_;
  }

  void Volume::recordTdePage (DKNSECTS sect, int pageInSect)
  {
    if (sect < 0 || sect >= static_cast<DKNSECTS> (tdeBm_.size ()) || pageInSect < 0 || pageInSect >= kSectNPages)
      {
	return;
      }
    const uint64_t bit = static_cast<uint64_t> (1) << pageInSect;
    if ((tdeBm_[static_cast<size_t> (sect)] & bit) == 0)
      {
	tdeBm_[static_cast<size_t> (sect)] |= bit;
	tdePages_.fetch_add (1, std::memory_order_relaxed);
      }
  }

  void Volume::updateHwm () noexcept
  {
    hwmPage_ = -1;
    for (DKNSECTS s = nsectTotal_ - 1; s >= 0; s--)
      {
	const uint64_t bm = read_.pagebm[static_cast<size_t> (s)];
	if (bm != 0)
	  {
	    hwmPage_ = static_cast<PAGEID> (static_cast<long> (s) * kSectNPages + (63 - __builtin_clzll (bm)));
	    break;
	  }
      }
  }

  bool Volume::isPageAllocated (long pageid) const noexcept
  {
    if (pageid < 0)
      {
	return false;
      }
    const long sect = pageid / kSectNPages;
    if (sect >= nsectTotal_)
      {
	return false;
      }
    return ((read_.pagebm[static_cast<size_t> (sect)] >> (pageid % kSectNPages)) & 1) != 0;
  }

  bool Volume::isRuntimeTempFile () const noexcept
  {
    if (listedInVinf_ || !isTempPurpose ())
      {
	return false;
      }
    const size_t slash = path_.rfind ('/');
    const size_t baseStart = (slash == std::string::npos) ? 0 : (slash + 1);
    const size_t tp = path_.rfind ("_t");
    if (tp == std::string::npos || tp < baseStart || tp + 2 >= path_.size ())
      {
	return false;
      }
    for (size_t i = tp + 2; i < path_.size (); i++)
      {
	if (path_[i] < '0' || path_[i] > '9')
	  {
	    return false;
	  }
      }
    return true;
  }
} // namespace cub_volmap
