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

#include "storage/RecordInspector.hpp"
#include "core/FormatUtil.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <unordered_set>

namespace cub_volmap
{
  namespace
  {
    constexpr long kChainMaxPages = 8192;
    constexpr int kOvfScanMaxPages = 64;
    constexpr long kOvfScanMaxElapsedMs = 10;
    constexpr int kOvfMaxChainHops = 4096;
    constexpr int kOvfOwnerProbeLimit = 256;
    constexpr long kChainMaxElapsedMs = 250;

    uint64_t ovfKey (int volid, long pageid) noexcept
    {
      return (static_cast<uint64_t> (static_cast<uint16_t> (volid)) << 32)
	     | static_cast<uint32_t> (pageid);
    }

    std::string formatOvfChunkSummary (const OvfPageInfo &ovf, int volid, long page, long slotid, bool shortForm)
    {
      const int nchunks = std::max (1, static_cast<int> (ovf.chain.size ()));
      const int idx = (slotid >= 0 && slotid < nchunks) ? static_cast<int> (slotid) : 0;
      int cVol = volid;
      long cPg = page;
      int cHdr = ovf.hdrBytes;
      int cUsed = ovf.usedBytes;
      int cCap = ovf.capBytes;
      int nxtVol = ovf.nextVolId;
      long nxtPg = ovf.nextPageId;
      if (!ovf.chain.empty ())
	{
	  const OvfChunkRef &ref = ovf.chain[static_cast<size_t> (idx)];
	  cVol = ref.volid;
	  cPg = ref.pageid;
	  cHdr = ref.hdrBytes;
	  cUsed = ref.usedBytes;
	  cCap = ref.capBytes;
	  if (idx + 1 < static_cast<int> (ovf.chain.size ()))
	    {
	      nxtVol = ovf.chain[static_cast<size_t> (idx + 1)].volid;
	      nxtPg = ovf.chain[static_cast<size_t> (idx + 1)].pageid;
	    }
	  else
	    {
	      nxtVol = -1;
	      nxtPg = -1;
	    }
	}
      char totBuf[32];
      if (ovf.lengthKnown)
	{
	  std::snprintf (totBuf, sizeof (totBuf), "%dB", ovf.totalLen);
	}
      else
	{
	  std::snprintf (totBuf, sizeof (totBuf), "?");
	}
      char usedBuf[32];
      if (ovf.lengthKnown || nxtPg >= 0)
	{
	  std::snprintf (usedBuf, sizeof (usedBuf), "%d", cUsed);
	}
      else
	{
	  std::snprintf (usedBuf, sizeof (usedBuf), "?");
	}
      char nxtBuf[40];
      if (nxtPg >= 0 && nxtVol >= 0)
	{
	  std::snprintf (nxtBuf, sizeof (nxtBuf), "next %d|%ld", nxtVol, nxtPg);
	}
      else
	{
	  std::snprintf (nxtBuf, sizeof (nxtBuf), "next (end)");
	}
      const bool isHead = (ovf.lengthKnown || ovf.isFirst) && (idx == 0);
      char out[256];
      if (shortForm)
	{
	  std::snprintf (out, sizeof (out), "OVF %d|%ld\nchunk %d/%d (%s)  %s/%dB",
			 cVol, cPg, idx + 1, nchunks, isHead ? "head" : "cont", usedBuf, cCap);
	}
      else
	{
	  std::snprintf (out, sizeof (out),
			 "OVF %d|%ld  chunk %d/%d (%s)  used %s/%dB  hdr %dB  total %s  %s",
			 cVol, cPg, idx + 1, nchunks, isHead ? "head" : "cont",
			 usedBuf, cCap, cHdr, totBuf, nxtBuf);
	}
      return out;
    }
  }

  RecordInspector::RecordInspector (VolumeRepository &vols, FileRegistry &files)
    : vols_ (vols), files_ (files)
  {
  }

  const std::string &RecordInspector::resolveClassName (FileEntry &f)
  {
    const unsigned gen = f.descGen.load (std::memory_order_acquire);
    if (f.classNameGen == gen && !f.className.empty ())
      {
	return f.className;
      }
    f.classNameGen = gen;
    f.className = "?";
    OID oid = f.classOid;
    const int prv = userAreaOffset ();
    std::vector<char> iopage;

    for (int hops = 0; hops < 2; hops++)
      {
	if (OID_ISNULL (&oid))
	  {
	    break;
	  }
	Volume *vol = vols_.findByVolId (oid.volid);
	if (vol == nullptr)
	  {
	    break;
	  }
	iopage.resize (static_cast<size_t> (vol->ioPageSize ()));
	if (!vol->readIoPage (oid.pageid, iopage.data ()))
	  {
	    break;
	  }
	const auto *hdrPrv = reinterpret_cast<const FILEIO_PAGE_RESERVED *> (iopage.data ());
	if (hdrPrv->pageid != oid.pageid || hdrPrv->volid != vol->volId () || (hdrPrv->pflag & 0x3) != 0)
	  {
	    break;
	  }
	const char *user = iopage.data () + prv;
	const int physMax = vol->userSize () / static_cast<int> (sizeof (SPAGE_SLOT));
	const int numSlots = reinterpret_cast<const SPAGE_HEADER *> (user)->num_slots;
	if (numSlots <= 0 || numSlots > physMax || oid.slotid < 0 || oid.slotid >= numSlots || oid.slotid >= physMax)
	  {
	    break;
	  }
	const auto *slot = reinterpret_cast<const SPAGE_SLOT *> (user + vol->userSize () - sizeof (SPAGE_SLOT))
			   - oid.slotid;
	if (slot->offset_to_record == 0 || slot->offset_to_record >= static_cast<unsigned> (vol->userSize ()))
	  {
	    break;
	  }
	const int userSize = vol->userSize ();
	const char *rec = user + slot->offset_to_record;
	int recAvail = userSize - static_cast<int> (slot->offset_to_record);
	if (slot->record_type == REC_RELOCATION)
	  {
	    if (recAvail < static_cast<int> (sizeof (OID)))
	      {
		break;
	      }
	    std::memcpy (&oid, rec, sizeof (OID));
	    continue;
	  }
	if (slot->record_type == REC_BIGONE)
	  {
	    if (recAvail < static_cast<int> (sizeof (OID)))
	      {
		break;
	      }
	    OID ovfOid;
	    std::memcpy (&ovfOid, rec, sizeof (OID));
	    vol = vols_.findByVolId (ovfOid.volid);
	    if (vol == nullptr)
	      {
		break;
	      }
	    iopage.resize (static_cast<size_t> (vol->ioPageSize ()));
	    if (!vol->readIoPage (ovfOid.pageid, iopage.data ()))
	      {
		break;
	      }
	    const auto *ovfPrv = reinterpret_cast<const FILEIO_PAGE_RESERVED *> (iopage.data ());
	    if (ovfPrv->pageid != ovfOid.pageid || ovfPrv->volid != vol->volId () || (ovfPrv->pflag & 0x3) != 0)
	      {
		break;
	      }
	    const int ovfHdr = static_cast<int> (sizeof (VPID) + sizeof (int));
	    if (vol->userSize () <= ovfHdr)
	      {
		break;
	      }
	    rec = iopage.data () + prv + ovfHdr;
	    recAvail = vol->userSize () - ovfHdr;
	  }
	else if (slot->record_type != REC_HOME && slot->record_type != REC_NEWHOME)
	  {
	    break;
	  }
	else if (slot->record_length > 0 && static_cast<int> (slot->record_length) < recAvail)
	  {
	    recAvail = static_cast<int> (slot->record_length);
	  }

	if (recAvail < 4)
	  {
	    break;
	  }
	unsigned int repidAndFlags = 0;
	std::memcpy (&repidAndFlags, rec, 4);
	repidAndFlags = __builtin_bswap32 (repidAndFlags);
	const unsigned int mvccFlags = (repidAndFlags >> OR_MVCC_FLAG_SHIFT_BITS) & OR_MVCC_FLAG_MASK;
	int hdrSize = 8;
	if (mvccFlags & OR_MVCC_FLAG_VALID_INSID)
	  {
	    hdrSize += 8;
	  }
	if (mvccFlags & OR_MVCC_FLAG_VALID_DELID)
	  {
	    hdrSize += 8;
	  }
	if (mvccFlags & OR_MVCC_FLAG_VALID_PREV_VERSION)
	  {
	    hdrSize += 8;
	  }
	const unsigned int offFlag = repidAndFlags & OR_OFFSET_SIZE_FLAG;
	const int offsetSize = (offFlag == OR_OFFSET_SIZE_1BYTE) ? 1 : (offFlag == OR_OFFSET_SIZE_2BYTE) ? 2 : 4;
	if (hdrSize + offsetSize > recAvail)
	  {
	    break;
	  }

	const char *table = rec + hdrSize;
	long var0Off = 0;
	if (offsetSize == 1)
	  {
	    var0Off = *reinterpret_cast<const unsigned char *> (table);
	  }
	else if (offsetSize == 2)
	  {
	    unsigned short v16 = 0;
	    std::memcpy (&v16, table, 2);
	    var0Off = static_cast<short> (__builtin_bswap16 (v16));
	  }
	else
	  {
	    unsigned int v32 = 0;
	    std::memcpy (&v32, table, 4);
	    var0Off = static_cast<int> (__builtin_bswap32 (v32));
	  }

	if (vol->hasOosStorageFormat ())
	  {
	    var0Off &= ~static_cast<long> (OR_VAR_FLAG_MASK);
	  }

	if (var0Off < 0 || var0Off > vol->userSize () || hdrSize + var0Off >= recAvail)
	  {
	    break;
	  }
	const char *ubase = iopage.data () + prv;
	const char *name = rec + hdrSize + var0Off;
	const long noff = name - ubase;
	if (noff < 0 || noff >= vol->userSize ())
	  {
	    break;
	  }
	const int len = *reinterpret_cast<const unsigned char *> (name);
	const int skip = (len != 0xFF) ? 1 : (1 + 4);
	if (hdrSize + var0Off + skip > recAvail || noff + skip > vol->userSize ())
	  {
	    break;
	  }
	size_t strLen = static_cast<size_t> (len);
	if (len == 0xFF)
	  {
	    uint32_t bigLen = 0;
	    std::memcpy (&bigLen, name + 1, sizeof (bigLen));
	    strLen = static_cast<size_t> (__builtin_bswap32 (bigLen));
	  }
	name += skip;
	const int maxBytes = std::min (vol->userSize () - static_cast<int> (name - ubase),
				       recAvail - static_cast<int> (name - rec));
	if (maxBytes <= 0)
	  {
	    break;
	  }
	size_t bound = std::min (static_cast<size_t> (maxBytes), strLen);
	if (const void *nul = std::memchr (name, '\0', bound))
	  {
	    bound = static_cast<size_t> (static_cast<const char *> (nul) - name);
	  }
	f.className.clear ();
	f.className.reserve (bound);
	for (size_t k = 0; k < bound; k++)
	  {
	    const unsigned char uc = static_cast<unsigned char> (name[k]);
	    f.className.push_back ((uc < 0x20 || uc == 0x7F) ? '?' : static_cast<char> (uc));
	  }
	break;
      }
    return f.className;
  }

  int RecordInspector::fetchClassRecord (OID oid, char *buf, int bufsz)
  {
    const int prv = userAreaOffset ();
    std::vector<char> iopage (static_cast<size_t> (vols_.maxIoPageSize ()));
    int total = -1;

    for (int hops = 0; hops < 3 && total < 0; hops++)
      {
	Volume *vol = vols_.findByVolId (oid.volid);
	if (vol == nullptr || OID_ISNULL (&oid) || !vol->readIoPage (oid.pageid, iopage.data ()))
	  {
	    break;
	  }
	const auto *pr = reinterpret_cast<const FILEIO_PAGE_RESERVED *> (iopage.data ());
	if (pr->pageid != oid.pageid || pr->volid != vol->volId () || (pr->pflag & 0x3) != 0)
	  {
	    break;
	  }
	const char *user = iopage.data () + prv;
	const int physMax = vol->userSize () / static_cast<int> (sizeof (SPAGE_SLOT));
	const int numSlots = reinterpret_cast<const SPAGE_HEADER *> (user)->num_slots;
	if (numSlots <= 0 || numSlots > physMax || oid.slotid < 0 || oid.slotid >= numSlots || oid.slotid >= physMax)
	  {
	    break;
	  }
	const auto *slot = reinterpret_cast<const SPAGE_SLOT *> (user + vol->userSize () - sizeof (SPAGE_SLOT))
			   - oid.slotid;
	if (slot->offset_to_record == 0 || slot->offset_to_record >= static_cast<unsigned> (vol->userSize ()))
	  {
	    break;
	  }
	const int recAvail = vol->userSize () - static_cast<int> (slot->offset_to_record);
	if (slot->record_type == REC_RELOCATION)
	  {
	    if (recAvail < static_cast<int> (sizeof (OID)))
	      {
		break;
	      }
	    std::memcpy (&oid, user + slot->offset_to_record, sizeof (OID));
	    continue;
	  }
	if (slot->record_type == REC_HOME || slot->record_type == REC_NEWHOME)
	  {
	    total = static_cast<int> (slot->record_length);
	    if (total > bufsz)
	      {
		total = bufsz;
	      }
	    if (total > recAvail)
	      {
		total = recAvail;
	      }
	    std::memcpy (buf, user + slot->offset_to_record, static_cast<size_t> (total));
	    break;
	  }
	if (slot->record_type == REC_BIGONE)
	  {
	    if (recAvail < static_cast<int> (sizeof (OID)))
	      {
		break;
	      }
	    OID ovf;
	    std::memcpy (&ovf, user + slot->offset_to_record, sizeof (OID));
	    VPID next{ovf.pageid, ovf.volid};
	    int copied = 0;
	    int length = -1;
	    bool firstPage = true;
	    while (next.pageid > 0 && copied < bufsz)
	      {
		Volume *ov = vols_.findByVolId (next.volid);
		if (ov == nullptr || !ov->readIoPage (next.pageid, iopage.data ()))
		  {
		    break;
		  }
		const auto *opr = reinterpret_cast<const FILEIO_PAGE_RESERVED *> (iopage.data ());
		if (opr->pageid != next.pageid || opr->volid != ov->volId () || (opr->pflag & 0x3) != 0)
		  {
		    copied = 0;
		    break;
		  }
		const char *ou = iopage.data () + prv;
		std::memcpy (&next, ou, sizeof (VPID));
		int off = 0;
		if (firstPage)
		  {
		    std::memcpy (&length, ou + sizeof (VPID), sizeof (int));
		    firstPage = false;
		    if (length <= 0)
		      {
			copied = 0;
			break;
		      }
		    off = static_cast<int> (sizeof (VPID) + sizeof (int));
		  }
		else
		  {
		    off = static_cast<int> (sizeof (VPID));
		  }
		int chunk = ov->userSize () - off;
		if (copied + chunk > bufsz)
		  {
		    chunk = bufsz - copied;
		  }
		std::memcpy (buf + copied, ou + off, static_cast<size_t> (chunk));
		copied += chunk;
		if (length >= 0 && copied >= length)
		  {
		    copied = length;
		    break;
		  }
	      }
	    total = copied;
	    break;
	  }
	break;
      }
    return total;
  }

  const std::string &RecordInspector::resolveIndexName (FileEntry &f)
  {
    const unsigned gen = f.descGen.load (std::memory_order_acquire);
    if (f.indexNameGen == gen && !f.indexName.empty ())
      {
	return f.indexName;
      }
    f.indexNameGen = gen;
    f.indexName = "?";
    std::vector<char> rec (64 * 1024);
    const int reclen = fetchClassRecord (f.classOid, rec.data (), static_cast<int> (rec.size ()));
    char needle[48];
    const int nlen = std::snprintf (needle, sizeof (needle), "%d|%d|%d",
				    static_cast<int> (f.vfid.volid), static_cast<int> (f.vfid.fileid),
				    static_cast<int> (f.rootPage));

    long best = -1;
    for (int i = 0; reclen > 0 && i + nlen < reclen; i++)
      {
	if (std::memcmp (rec.data () + i, needle, static_cast<size_t> (nlen)) != 0 || rec[static_cast<size_t> (i + nlen)] != '\0')
	  {
	    continue;
	  }
	if (i < 1 || static_cast<unsigned char> (rec[static_cast<size_t> (i - 1)]) != static_cast<unsigned char> (nlen))
	  {
	    continue;
	  }
	for (long pos = i - 2; pos >= 1 && pos > i - 512; pos--)
	  {
	    const int len = static_cast<unsigned char> (rec[static_cast<size_t> (pos)]);
	    if (len >= 1 && len < 64 && pos + 1 + len < reclen && rec[static_cast<size_t> (pos + 1 + len)] == '\0')
	      {
		bool ok = true;
		for (int k = 0; k < len; k++)
		  {
		    const char c = rec[static_cast<size_t> (pos + 1 + k)];
		    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')
			  || c == '_' || c == '.' || c == '#' || c == '$'))
		      {
			ok = false;
			break;
		      }
		  }
		if (ok)
		  {
		    f.indexName.assign (rec.data () + pos + 1, static_cast<size_t> (len));
		    best = pos;
		    break;
		  }
	      }
	  }
	if (best >= 0)
	  {
	    break;
	  }
      }
    return f.indexName;
  }

  int RecordInspector::findOverflowOwnerFile (int ovfIdx, unsigned refreshGen)
  {
    if (ovfIdx < 0 || ovfIdx >= files_.count ())
      {
	return -1;
      }
    if (memoNFiles_ != files_.count () || memoGen_ != refreshGen)
      {
	memoOvfOwner_.clear ();
	memoNFiles_ = files_.count ();
	memoGen_ = refreshGen;
      }
    const auto mit = memoOvfOwner_.find (ovfIdx);
    if (mit != memoOvfOwner_.end ())
      {
	return mit->second;
      }

    const FileEntry &ovf = files_[ovfIdx];
    std::vector<char> iop;
    const int prv = userAreaOffset ();
    int foundOwner = -1;
    int heapsProbed = 0;

    for (int i = 0; i < files_.count () && heapsProbed < kOvfOwnerProbeLimit; i++)
      {
	const FileEntry &hf = files_[i];
	if (hf.ftype != FILE_HEAP && hf.ftype != FILE_HEAP_REUSE_SLOTS)
	  {
	    continue;
	  }
	Volume *hv = vols_.findByVolId (hf.vfid.volid);
	if (hv == nullptr)
	  {
	    continue;
	  }
	heapsProbed++;
	iop.resize (static_cast<size_t> (hv->ioPageSize ()));
	PAGEID cands[2];
	int ncands = 0;
	if (hf.rootPage >= 0 && hf.rootPage < hv->totalPages ())
	  {
	    cands[ncands++] = hf.rootPage;
	  }
	else
	  {
	    for (int guess = 1; guess <= 2; guess++)
	      {
		const long hpg = static_cast<long> (hf.vfid.fileid) + guess;
		if (hpg >= 0 && hpg < hv->totalPages ())
		  {
		    cands[ncands++] = static_cast<PAGEID> (hpg);
		  }
	      }
	  }
	for (int ci = 0; ci < ncands; ci++)
	  {
	    const PAGEID hpg = cands[ci];
	    if (!hv->readIoPage (hpg, iop.data ()))
	      {
		continue;
	      }
	    const auto *pr = reinterpret_cast<const FILEIO_PAGE_RESERVED *> (iop.data ());
	    if (pr->ptype != PAGE_HEAP || (pr->pflag & 0x3) != 0 || pr->pageid != hpg
		|| pr->volid != hf.vfid.volid)
	      {
		continue;
	      }
	    if (classifyHeapSlot (*hv, iop.data (), 0) != HeapSlotKind::HeapHdrStats)
	      {
		continue;
	      }
	    const char *ud = iop.data () + prv;
	    const int us = hv->userSize ();
	    const auto *sl0 = reinterpret_cast<const SPAGE_SLOT *> (ud + us - sizeof (SPAGE_SLOT));
	    if (sl0->offset_to_record == 0 || sl0->record_length < sizeof (HEAP_HDR_STATS_PREFIX)
		|| static_cast<int> (sl0->offset_to_record) + static_cast<int> (sizeof (HEAP_HDR_STATS_PREFIX)) > us)
	      {
		continue;
	      }
	    HEAP_HDR_STATS_PREFIX hdr{};
	    std::memcpy (&hdr, ud + sl0->offset_to_record, sizeof (hdr));
	    if (hdr.ovf_vfid.fileid > 0 && hdr.ovf_vfid.volid == ovf.vfid.volid
		&& hdr.ovf_vfid.fileid == ovf.vfid.fileid)
	      {
		foundOwner = i;
		break;
	      }
	    break;
	  }
	if (foundOwner >= 0)
	  {
	    break;
	  }
      }
    memoOvfOwner_[ovfIdx] = foundOwner;
    return foundOwner;
  }

  std::string RecordInspector::fileLabel (int fileIdx)
  {
    if (fileIdx < 0 || fileIdx >= files_.count ())
      {
	return "(unknown)";
      }
    FileEntry &f = files_[fileIdx];
    if (!OID_ISNULL (&f.classOid))
      {
	const std::string &cn = resolveClassName (f);
	if (f.ftype == FILE_BTREE || f.ftype == FILE_BTREE_OVERFLOW_KEY)
	  {
	    const std::string &in = resolveIndexName (f);
	    return cn + " " + in;
	  }
	return cn;
      }
    return std::string (FileTypeInfo::fileTypeName (f.ftype)) + " (system)";
  }

  std::string RecordInspector::fileIdentityLine (const Volume &vol, long sect, int trackerState, bool ascii)
  {
    const int ow0 = (sect >= 0 && sect < vol.nSectTotal ()) ? vol.read ().owner[static_cast<size_t> (sect)] : -1;
    if (ow0 < 0 || ow0 >= files_.count ())
      {
	return (sect >= 0) ? "(no owning file)" : "";
      }
    FileEntry &f0 = files_[ow0];
    const int k0 = FileTypeInfo::kindIndex (f0.ftype);
    const int role0 = FileTypeInfo::objectRole (f0.ftype);
    std::string n0;
    if (OID_ISNULL (&f0.classOid))
      {
	n0 = FileTypeInfo::fileTypeName (f0.ftype);
      }
    else if (k0 == 1 && role0 != 2)
      {
	n0 = resolveIndexName (f0);
      }
    else
      {
	n0 = resolveClassName (f0);
      }

    const Volume *fv = vols_.findByVolId (f0.vfid.volid);
    const bool isTempFile
	= (f0.ftype == FILE_TEMP || f0.ftype == FILE_QUERY_AREA || vol.isTempPurpose ()
	   || (fv != nullptr && fv->isTempPurpose ()));
    const char *trk = (trackerState != 1 || isTempFile || f0.tracked == 1) ? ""
		      : (f0.tracked == 2) ? " [dropped, awaiting vacuum]"
					  : " [not in the file tracker]";
    char buf[256];
    if (!OID_ISNULL (&f0.classOid))
      {
	int tot9 = 0, ord9 = 1;
	for (int i9 = 0; i9 < files_.count (); i9++)
	  {
	    const FileEntry &f9 = files_[i9];
	    if (f9.isTombstone () || OID_ISNULL (&f9.classOid) || !OID_EQ (&f9.classOid, &f0.classOid))
	      {
		continue;
	      }
	    tot9++;
	    const int r9 = FileTypeInfo::objectRole (f9.ftype);
	    if (&f9 != &f0
		&& (r9 < role0 || (r9 == role0 && f9.vfid.fileid < f0.vfid.fileid)
		    || (r9 == role0 && f9.vfid.fileid == f0.vfid.fileid && f9.vfid.volid < f0.vfid.volid)))
	      {
		ord9++;
	      }
	  }
	const char *tag0 = (f0.ftype == FILE_OOS) ? ansi::tagOos (ascii)
			   : (role0 == 2) ? ansi::tagOvf (ascii)
			   : (k0 == 0) ? ansi::kTagH : (k0 == 1) ? ansi::kTagI : "";
	const char *suf0 = (f0.ftype == FILE_OOS) ? " oos" : (role0 == 2) ? " ovf" : "";
	std::snprintf (buf, sizeof (buf), "%s%s%s (%d sect \xc2\xb7 file %d/%d)%s",
		       tag0, n0.c_str (), suf0, f0.sectorsSeen, ord9, tot9, trk);
      }
    else
      {
	std::snprintf (buf, sizeof (buf), "%s (%d sectors)%s", n0.c_str (), f0.sectorsSeen, trk);
      }
    return buf;
  }

  bool RecordInspector::isOosHeaderPage (const Volume &vol, long page) const noexcept
  {
    if (page < 0)
      {
	return false;
      }
    const long sect = page / kSectNPages;
    if (sect < 0 || sect >= vol.nSectTotal ())
      {
	return false;
      }
    const int ow = vol.read ().owner[static_cast<size_t> (sect)];
    if (ow < 0 || ow >= files_.count ())
      {
	return false;
      }
    const FileEntry &f = files_[ow];
    return f.ftype == FILE_OOS && f.vfid.volid == vol.volId () && static_cast<long> (f.rootPage) == page;
  }

  void RecordInspector::invalidateOvfCache () noexcept
  {
    ovfCache_.fileIdx = -1;
    ovfCache_.complete = false;
    ovfCache_.nodes.clear ();
    ovfCache_.prevOf.clear ();
  }

  void RecordInspector::ensureOvfFileCache (int fileIdx) const
  {
    if (fileIdx < 0 || fileIdx >= files_.count ())
      {
	return;
      }
    if (ovfCache_.fileIdx == fileIdx)
      {
	return;
      }
    ovfCache_.fileIdx = fileIdx;
    ovfCache_.complete = true;
    ovfCache_.nodes.clear ();
    ovfCache_.prevOf.clear ();

    const int prv = userAreaOffset ();
    const int hdrLen = prv + kOvfFirstHdrBytes;
    if (hdrLen > 128)
      {
	ovfCache_.complete = false;
	return;
      }

    int scanned = 0;
    struct timespec t0{};
    clock_gettime (CLOCK_MONOTONIC, &t0);
    char hdr[128];
    for (int vi = 0; vi < vols_.count () && ovfCache_.complete; vi++)
      {
	Volume &v = vols_.at (vi);
	const auto &r = v.read ();
	const long nsect = v.nSectTotal ();
	for (long s = 0; s < nsect && ovfCache_.complete; s++)
	  {
	    if (r.owner[static_cast<size_t> (s)] != fileIdx)
	      {
		continue;
	      }
	    const uint64_t bm = r.pagebm[static_cast<size_t> (s)];
	    if (bm == 0)
	      {
		continue;
	      }
	    for (int b = 0; b < kSectNPages; b++)
	      {
		if (((bm >> b) & 1ULL) == 0)
		  {
		    continue;
		  }
		if (scanned >= kOvfScanMaxPages)
		  {
		    ovfCache_.complete = false;
		    break;
		  }
		if (scanned > 0 && (scanned & 7) == 0)
		  {
		    struct timespec tn{};
		    clock_gettime (CLOCK_MONOTONIC, &tn);
		    const long elapsedMs = (tn.tv_sec - t0.tv_sec) * 1000 + (tn.tv_nsec - t0.tv_nsec) / 1000000;
		    if (elapsedMs >= kOvfScanMaxElapsedMs)
		      {
			ovfCache_.complete = false;
			break;
		      }
		  }
		scanned++;
		const long p = s * kSectNPages + b;
		const off_t off = static_cast<off_t> (p) * v.ioPageSize ();
		if (v.readRaw (hdr, static_cast<size_t> (hdrLen), off) != hdrLen)
		  {
		    continue;
		  }
		const auto *pr = reinterpret_cast<const FILEIO_PAGE_RESERVED *> (hdr);
		if (pr->pageid != static_cast<PAGEID> (p) || pr->volid != v.volId ()
		    || (pr->pflag & 0x3) != 0 || pr->ptype != PAGE_OVERFLOW)
		  {
		    continue;
		  }
		const char *ud = hdr + prv;
		int nextPg = -1;
		short nextVid = -1;
		int firstLen = -1;
		std::memcpy (&nextPg, ud, sizeof (int));
		std::memcpy (&nextVid, ud + 4, sizeof (short));
		std::memcpy (&firstLen, ud + 8, sizeof (int));

		const uint64_t key = ovfKey (v.volId (), p);
		OvfNode node;
		node.volid = v.volId ();
		node.pageid = p;
		node.nextVolId = (nextPg >= 0) ? static_cast<int> (nextVid) : -1;
		node.nextPageId = nextPg;
		node.firstLen = firstLen;
		node.userSize = v.userSize ();
		ovfCache_.nodes[key] = node;

		if (node.nextPageId >= 0 && node.nextVolId >= 0)
		  {
		    const uint64_t nk = ovfKey (node.nextVolId, node.nextPageId);
		    if (nk != key)
		      {
			ovfCache_.prevOf[nk] = key;
		      }
		  }
	      }
	  }
      }
  }

  OvfPageInfo RecordInspector::inspectOvfPage (const Volume &vol, long pg, const char *iopage, bool withChain) const
  {
    OvfPageInfo out;
    if (iopage == nullptr || pg < 0)
      {
	return out;
      }
    const auto *pr = reinterpret_cast<const FILEIO_PAGE_RESERVED *> (iopage);
    if (pr->pageid != static_cast<PAGEID> (pg) || pr->volid != vol.volId ()
	|| (pr->pflag & 0x3) != 0 || pr->ptype != PAGE_OVERFLOW)
      {
	return out;
      }

    const int prv = userAreaOffset ();
    const char *ud = iopage + prv;
    int curNextPg = -1;
    short curNextVid = -1;
    int curFirstLen = -1;
    std::memcpy (&curNextPg, ud, sizeof (int));
    std::memcpy (&curNextVid, ud + 4, sizeof (short));
    std::memcpy (&curFirstLen, ud + 8, sizeof (int));

    out.valid = true;
    out.nextPageId = curNextPg;
    out.nextVolId = (curNextPg >= 0) ? static_cast<int> (curNextVid) : -1;

    const long psec = pg / kSectNPages;
    const int ow = (psec >= 0 && psec < vol.nSectTotal ()) ? vol.read ().owner[static_cast<size_t> (psec)] : -1;
    const bool haveOvfCache = (ow >= 0 && ow < files_.count ());
    if (haveOvfCache)
      {
	ensureOvfFileCache (ow);
      }

    const uint64_t curKey = ovfKey (vol.volId (), pg);
    uint64_t headKey = curKey;
    int stepsFromHead = 0;
    if (haveOvfCache && ovfCache_.fileIdx == ow)
      {
	std::unordered_set<uint64_t> seen;
	seen.insert (curKey);
	for (int h = 0; h < kOvfMaxChainHops; h++)
	  {
	    const auto it = ovfCache_.prevOf.find (headKey);
	    if (it == ovfCache_.prevOf.end () || seen.count (it->second) != 0)
	      {
		break;
	      }
	    headKey = it->second;
	    seen.insert (headKey);
	    stepsFromHead++;
	  }
      }

    auto readNode = [&] (int vid, long pid, OvfNode &nodeOut) -> bool
    {
      if (vid == vol.volId () && pid == pg)
	{
	  nodeOut.volid = vol.volId ();
	  nodeOut.pageid = pg;
	  nodeOut.nextVolId = out.nextVolId;
	  nodeOut.nextPageId = curNextPg;
	  nodeOut.firstLen = curFirstLen;
	  nodeOut.userSize = vol.userSize ();
	  return true;
	}
      const uint64_t k = ovfKey (vid, pid);
      if (haveOvfCache && ovfCache_.fileIdx == ow)
	{
	  const auto it = ovfCache_.nodes.find (k);
	  if (it != ovfCache_.nodes.end ())
	    {
	      nodeOut = it->second;
	      return true;
	    }
	}
      Volume *nv = vols_.findByVolId (static_cast<INT16> (vid));
      const int hdrLen = prv + kOvfFirstHdrBytes;
      if (nv == nullptr || pid < 0 || pid >= nv->totalPages () || hdrLen > 128)
	{
	  return false;
	}
      char hdr[128];
      const off_t off = static_cast<off_t> (pid) * nv->ioPageSize ();
      if (nv->readRaw (hdr, static_cast<size_t> (hdrLen), off) != hdrLen)
	{
	  return false;
	}
      const auto *npr = reinterpret_cast<const FILEIO_PAGE_RESERVED *> (hdr);
      if (npr->pageid != static_cast<PAGEID> (pid) || npr->volid != nv->volId ()
	  || (npr->pflag & 0x3) != 0 || npr->ptype != PAGE_OVERFLOW)
	{
	  return false;
	}
      const char *nud = hdr + prv;
      int npg = -1;
      short nvid = -1;
      int flen = -1;
      std::memcpy (&npg, nud, sizeof (int));
      std::memcpy (&nvid, nud + 4, sizeof (short));
      std::memcpy (&flen, nud + 8, sizeof (int));
      nodeOut.volid = nv->volId ();
      nodeOut.pageid = pid;
      nodeOut.nextVolId = (npg >= 0) ? static_cast<int> (nvid) : -1;
      nodeOut.nextPageId = npg;
      nodeOut.firstLen = flen;
      nodeOut.userSize = nv->userSize ();
      return true;
    };

    std::vector<OvfNode> nodes;
    bool chainEndsCleanly = false;
    {
      std::unordered_set<uint64_t> seen;
      int curVid = static_cast<int> (static_cast<INT16> (headKey >> 32));
      long curPg = static_cast<long> (static_cast<INT32> (headKey & 0xFFFFFFFFu));
      for (int h = 0; h < kOvfMaxChainHops; h++)
	{
	  const uint64_t k = ovfKey (curVid, curPg);
	  if (seen.count (k) != 0)
	    {
	      break;
	    }
	  seen.insert (k);
	  OvfNode node;
	  if (!readNode (curVid, curPg, node))
	    {
	      break;
	    }
	  nodes.push_back (node);
	  if (node.nextPageId < 0 || node.nextVolId < 0)
	    {
	      chainEndsCleanly = true;
	      break;
	    }
	  curVid = node.nextVolId;
	  curPg = node.nextPageId;
	}
    }

    int curIdx = -1;
    for (int i = 0; i < static_cast<int> (nodes.size ()); i++)
      {
	if (nodes[static_cast<size_t> (i)].volid == vol.volId ()
	    && nodes[static_cast<size_t> (i)].pageid == pg)
	  {
	    curIdx = i;
	    break;
	  }
      }

    if (curIdx >= 0 && !nodes.empty ())
      {
	const OvfNode &head = nodes[0];
	const int n = static_cast<int> (nodes.size ());
	const int capFirst = std::max (0, head.userSize - kOvfFirstHdrBytes);
	long long prevCapSum = 0;
	long long totalCap = 0;
	for (int i = 0; i < n; i++)
	  {
	    const int h = (i == 0) ? kOvfFirstHdrBytes : kOvfRestHdrBytes;
	    const int c = std::max (0, nodes[static_cast<size_t> (i)].userSize - h);
	    if (i < n - 1)
	      {
		prevCapSum += c;
	      }
	    totalCap += c;
	  }

	const bool fileCacheComplete = (ow >= 0 && ovfCache_.fileIdx == ow && ovfCache_.complete);
	const bool lenFitsChain = (head.firstLen >= 0 && static_cast<long long> (head.firstLen) <= totalCap
				   && (!chainEndsCleanly || static_cast<long long> (head.firstLen) > prevCapSum
				       || (n == 1 && head.firstLen == 0)));
	const bool headConfirmed = (fileCacheComplete && head.firstLen >= 0 && static_cast<long long> (head.firstLen) <= totalCap)
				   || (stepsFromHead > 0 && lenFitsChain)
				   || (stepsFromHead == 0 && n >= 2 && chainEndsCleanly && lenFitsChain);

	if (headConfirmed && (stepsFromHead > 0 || capFirst >= 0))
	  {
	    out.isFirst = (curIdx == 0);
	    out.lengthKnown = true;
	    out.totalLen = head.firstLen;
	    out.chunkIndex = curIdx;
	    out.chainLen = n;
	    out.headVolId = head.volid;
	    out.headPageId = head.pageid;

	    long long rem = std::max (0, head.firstLen);
	    if (withChain)
	      {
		out.chain.reserve (static_cast<size_t> (n));
	      }
	    for (int i = 0; i < n; i++)
	      {
		const OvfNode &nd = nodes[static_cast<size_t> (i)];
		const int hb = (i == 0) ? kOvfFirstHdrBytes : kOvfRestHdrBytes;
		const int cb = std::max (0, nd.userSize - hb);
		const int ub = static_cast<int> (std::min<long long> (rem, cb));
		rem -= ub;
		if (i == curIdx)
		  {
		    out.hdrBytes = hb;
		    out.capBytes = cb;
		    out.usedBytes = ub;
		  }
		if (withChain)
		  {
		    OvfChunkRef ref;
		    ref.volid = nd.volid;
		    ref.pageid = nd.pageid;
		    ref.hdrBytes = hb;
		    ref.capBytes = cb;
		    ref.usedBytes = ub;
		    out.chain.push_back (ref);
		  }
	      }
	    return out;
	  }
      }

    /* Fallback when head length could not be resolved safely (e.g. >kOvfScanMaxPages OVF file tail
     * or owner unresolved during background scan). */
    out.isFirst = (stepsFromHead == 0 && curNextPg < 0 && ow >= 0 && ovfCache_.fileIdx == ow && ovfCache_.complete);
    out.lengthKnown = false;
    out.hdrBytes = out.isFirst ? kOvfFirstHdrBytes : kOvfRestHdrBytes;
    out.capBytes = std::max (0, vol.userSize () - out.hdrBytes);
    out.usedBytes = (curNextPg >= 0) ? out.capBytes : 0;
    out.totalLen = -1;
    out.chunkIndex = (curIdx >= 0) ? curIdx : stepsFromHead;
    out.chainLen = std::max (1, static_cast<int> (nodes.size ()));
    if (!nodes.empty ())
      {
	out.headVolId = nodes[0].volid;
	out.headPageId = nodes[0].pageid;
      }
    if (withChain)
      {
	if (nodes.empty ())
	  {
	    OvfChunkRef ref;
	    ref.volid = vol.volId ();
	    ref.pageid = pg;
	    ref.hdrBytes = out.hdrBytes;
	    ref.capBytes = out.capBytes;
	    ref.usedBytes = out.usedBytes;
	    out.chain.push_back (ref);
	  }
	else
	  {
	    out.chain.reserve (nodes.size ());
	    for (size_t i = 0; i < nodes.size (); i++)
	      {
		const OvfNode &nd = nodes[i];
		const int hb = (i == 0 && out.isFirst) ? kOvfFirstHdrBytes : kOvfRestHdrBytes;
		const int cb = std::max (0, nd.userSize - hb);
		OvfChunkRef ref;
		ref.volid = nd.volid;
		ref.pageid = nd.pageid;
		ref.hdrBytes = hb;
		ref.capBytes = cb;
		ref.usedBytes = (nd.nextPageId >= 0) ? cb : 0;
		out.chain.push_back (ref);
	      }
	  }
      }
    return out;
  }

  SlottedPageInfo RecordInspector::probeSlotDir (const Volume &vol, long pg, const char *iop) const
  {
    SlottedPageInfo out;
    out.alloc = vol.isPageAllocated (pg);
    if (!out.alloc)
      {
	return out;
      }
    if (iop == nullptr)
      {
	out.readFailed = true;
	return out;
      }
    const auto *pr0 = reinterpret_cast<const FILEIO_PAGE_RESERVED *> (iop);
    if (pr0->pageid != static_cast<PAGEID> (pg) || pr0->volid != vol.volId ())
      {
	out.headerMismatch = true;
	out.hdrVolId = static_cast<int> (pr0->volid);
	out.hdrPageId = static_cast<long> (pr0->pageid);
	out.ptype = static_cast<int> (pr0->ptype);
	return out;
      }
    if ((pr0->pflag & 0x3) != 0)
      {
	out.encrypted = true;
	out.ptype = static_cast<int> (pr0->ptype);
	return out;
      }
    out.ptype = static_cast<int> (pr0->ptype);
    out.slotted = isSlottedDataPage (pr0->ptype);

    if (pr0->ptype == PAGE_OVERFLOW)
      {
	out.slotted = false;
	out.ovf = true;
	out.ovfInfo = inspectOvfPage (vol, pg, iop, true);
	out.ovfNextPageId = out.ovfInfo.nextPageId;
	out.ovfNextVolId = out.ovfInfo.nextVolId;
	out.ovfLen = out.ovfInfo.totalLen;
	out.nsl = std::max (1, out.ovfInfo.chainLen);
	return out;
      }
    if (!out.slotted)
      {
	return out;
      }

    const auto *sp = reinterpret_cast<const SPAGE_HEADER *> (iop + userAreaOffset ());
    const int physmax = vol.userSize () / static_cast<int> (sizeof (SPAGE_SLOT));
    const bool ok = (sp->num_slots >= 0 && sp->num_slots <= physmax && sp->num_records >= 0
		     && sp->num_records <= sp->num_slots && sp->total_free >= 0 && sp->total_free <= vol.userSize ()
		     && sp->cont_free >= 0 && sp->cont_free <= sp->total_free && sp->offset_to_free_area >= 0
		     && sp->offset_to_free_area <= vol.userSize () && FileTypeInfo::isValidAnchor (sp->anchor_type));
    if (ok)
      {
	out.nsl = sp->num_slots;
      }
    else if (sp->num_slots >= 0 && sp->num_slots <= physmax)
      {
	out.corruptNsl = sp->num_slots;
	out.nsl = sp->num_slots;
      }
    else
      {
	out.corruptHeader = true;
	out.corruptNsl = sp->num_slots;
	out.slotted = false;
      }
    return out;
  }

  bool RecordInspector::isHeapBestspaceMapPage (const Volume &vol, const char *iopage) noexcept
  {
    const int prv = userAreaOffset ();
    const auto *pr = reinterpret_cast<const FILEIO_PAGE_RESERVED *> (iopage);
    if (pr->ptype != PAGE_HEAP)
      {
	return false;
      }
    const int userSz = vol.userSize ();
    const auto *sp = reinterpret_cast<const SPAGE_HEADER *> (iopage + prv);
    const int physMax = userSz / static_cast<int> (sizeof (SPAGE_SLOT));
    if (sp->num_slots < 1 || sp->num_slots > physMax)
      {
	return false;
      }
    const auto *slots = reinterpret_cast<const SPAGE_SLOT *> (iopage + prv + userSz - sizeof (SPAGE_SLOT));
    const SPAGE_SLOT &sl0 = slots[0];
    if (sl0.offset_to_record > 0 && sl0.record_length == sizeof (HEAP_CHAIN)
	&& static_cast<int> (sl0.offset_to_record) + static_cast<int> (sizeof (HEAP_CHAIN)) <= userSz)
      {
	HEAP_CHAIN chain{};
	std::memcpy (&chain, iopage + prv + sl0.offset_to_record, sizeof (chain));
	return (chain.flags & HEAP_PAGE_FLAG_BESTSPACE) != 0;
      }
    return false;
  }

  HeapSlotKind RecordInspector::classifyHeapSlot (const Volume &vol, const char *iopage, int slotid) noexcept
  {
    const int prv = userAreaOffset ();
    const auto *pr = reinterpret_cast<const FILEIO_PAGE_RESERVED *> (iopage);
    if (pr->ptype != PAGE_HEAP)
      {
	return HeapSlotKind::UserRecord;
      }
    const int userSz = vol.userSize ();
    const auto *sp = reinterpret_cast<const SPAGE_HEADER *> (iopage + prv);
    const int physMax = userSz / static_cast<int> (sizeof (SPAGE_SLOT));
    if (sp->num_slots < 1 || sp->num_slots > physMax || slotid < 0 || slotid >= sp->num_slots)
      {
	return HeapSlotKind::UserRecord;
      }
    const auto *sl = reinterpret_cast<const SPAGE_SLOT *> (iopage + prv + userSz - sizeof (SPAGE_SLOT)) - slotid;
    if (sl->offset_to_record == 0)
      {
	return HeapSlotKind::UserRecord;
      }
    if (slotid == 0)
      {
	if (sl->record_length == sizeof (HEAP_CHAIN))
	  {
	    return HeapSlotKind::HeapChain;
	  }
	if (sl->record_length > sizeof (HEAP_CHAIN))
	  {
	    return HeapSlotKind::HeapHdrStats;
	  }
	return HeapSlotKind::UserRecord;
      }
    if (slotid == 1 && isHeapBestspaceMapPage (vol, iopage))
      {
	return HeapSlotKind::BestspaceMap;
      }
    return HeapSlotKind::UserRecord;
  }

  void RecordInspector::countPageDeadStats (const Volume &vol, const char *iopage, long &delOut, long &deadOut) const
  {
    const int prv = userAreaOffset ();
    const auto *pr = reinterpret_cast<const FILEIO_PAGE_RESERVED *> (iopage);
    if ((pr->pflag & 0x3) != 0)
      {
	return;
      }
    if (pr->ptype == PAGE_HEAP && isHeapBestspaceMapPage (vol, iopage))
      {
	return;
      }
    const auto *sp = reinterpret_cast<const SPAGE_HEADER *> (iopage + prv);
    if (sp->num_slots < 0 || sp->num_slots > vol.userSize () / static_cast<int> (sizeof (SPAGE_SLOT)))
      {
	return;
      }
    for (int i = 0; i < sp->num_slots; i++)
      {
	if (pr->ptype == PAGE_HEAP && i == 0)
	  {
	    continue;
	  }
	const auto *sl = reinterpret_cast<const SPAGE_SLOT *> (iopage + prv + vol.userSize () - sizeof (SPAGE_SLOT)) - i;
	if (sl->record_type == REC_MARKDELETED || sl->record_type == REC_DELETED_WILL_REUSE
	    || sl->offset_to_record == 0)
	  {
	    delOut++;
	  }
	else if (pr->ptype == PAGE_HEAP && (sl->record_type == REC_HOME || sl->record_type == REC_NEWHOME)
		 && sl->record_length >= 8 && static_cast<int> (sl->offset_to_record) + 4 <= vol.userSize ())
	  {
	    unsigned int w = 0;
	    std::memcpy (&w, iopage + prv + sl->offset_to_record, sizeof (w));
	    if ((__builtin_bswap32 (w) >> 24) & 0x02)
	      {
		deadOut++;
	      }
	  }
      }
  }

  void RecordInspector::peekPage (Volume &vol, long pageid, std::string &summaryOut, bool &isFtabOut,
				  const char *preReadPage)
  {
    summaryOut.clear ();
    isFtabOut = false;
    std::vector<char> iopage;
    const char *pageData = preReadPage;
    if (pageData == nullptr)
      {
	iopage.resize (static_cast<size_t> (vol.ioPageSize ()));
	if (!vol.readIoPage (static_cast<PAGEID> (pageid), iopage.data ()))
	  {
	    return;
	  }
	pageData = iopage.data ();
      }
    const auto *pr = reinterpret_cast<const FILEIO_PAGE_RESERVED *> (pageData);
    if (pr->pageid != static_cast<PAGEID> (pageid) || pr->volid != vol.volId ())
      {
	return;
      }
    if ((pr->pflag & 0x3) != 0)
      {
	summaryOut = " \xe2\x80\xba TDE encrypted";
	return;
      }
    if (pr->ptype == PAGE_FTAB)
      {
	isFtabOut = true;
      }
    else if (pr->ptype == PAGE_OVERFLOW)
      {
	const OvfPageInfo ovf = inspectOvfPage (vol, pageid, pageData, false);
	if (ovf.valid)
	  {
	    char buf[96];
	    if (ovf.lengthKnown)
	      {
		std::snprintf (buf, sizeof (buf), " \xe2\x80\xba OVF %d/%d used %d/%dB total %dB",
			       ovf.chunkIndex + 1, ovf.chainLen, ovf.usedBytes, ovf.capBytes, ovf.totalLen);
	      }
	    else if (ovf.nextPageId >= 0 && ovf.nextVolId >= 0)
	      {
		std::snprintf (buf, sizeof (buf), " \xe2\x80\xba OVF next %d|%d cap %dB",
			       ovf.nextVolId, ovf.nextPageId, ovf.capBytes);
	      }
	    else
	      {
		std::snprintf (buf, sizeof (buf), " \xe2\x80\xba OVF next (end) cap %dB", ovf.capBytes);
	      }
	    summaryOut = buf;
	  }
      }
    else if (isSlottedDataPage (pr->ptype))
      {
	const auto *sp = reinterpret_cast<const SPAGE_HEADER *> (pageData + userAreaOffset ());
	if (sp->num_slots >= 0 && sp->num_slots <= vol.userSize () / static_cast<int> (sizeof (SPAGE_SLOT)))
	  {
	    char buf[80];
	    std::snprintf (buf, sizeof (buf), " \xe2\x80\xba slots %d recs %d free %dB",
			   sp->num_slots, sp->num_records, sp->total_free);
	    summaryOut = buf;
	  }
	else
	  {
	    summaryOut = " \xe2\x80\xba corrupt SPAGE_HEADER";
	  }
      }
    else
      {
	signed char c0 = -1;
	const std::string ptag = FileTypeInfo::pageTypeTag (pr->ptype, c0);
	char buf[64];
	std::snprintf (buf, sizeof (buf), " \xe2\x80\xba %s page (non-slotted)", ptag.c_str ());
	summaryOut = buf;
      }
  }

  std::string RecordInspector::describeVolumeHeader (Volume &vol, const char *preReadPage)
  {
    std::vector<char> iopage;
    const char *pageData = preReadPage;
    const size_t pageSize = static_cast<size_t> (vol.ioPageSize ());
    if (pageData == nullptr)
      {
	iopage.resize (pageSize);
	if (!vol.readIoPage (0, iopage.data ()))
	  {
	    return "volume header p0: read failed";
	  }
	pageData = iopage.data ();
      }
    const size_t magicLen = std::strlen (CUBRID_MAGIC_DATABASE_VOLUME);
    int hdrOff = userAreaOffset ();
    if (static_cast<size_t> (hdrOff) + sizeof (DISK_VOLUME_HEADER) <= pageSize
	&& std::strncmp (pageData + hdrOff + offsetof (DISK_VOLUME_HEADER, magic), CUBRID_MAGIC_DATABASE_VOLUME,
			 magicLen)
	   != 0
	&& std::strncmp (pageData + 16 + offsetof (DISK_VOLUME_HEADER, magic), CUBRID_MAGIC_DATABASE_VOLUME,
			 magicLen)
	   == 0)
      {
	hdrOff = 16;
      }
    const char *base = pageData + hdrOff;
    const auto *vhdr = reinterpret_cast<const DISK_VOLUME_HEADER *> (base);
    char ts[32] = "?";
    const time_t t = static_cast<time_t> (vhdr->db_creation);
    struct tm tmv;
    if (localtime_r (&t, &tmv) != nullptr)
      {
	std::strftime (ts, sizeof (ts), "%Y-%m-%d %H:%M", &tmv);
      }
    else
      {
	std::snprintf (ts, sizeof (ts), "?(%lld)", static_cast<long long> (vhdr->db_creation));
      }

    char tail[128];
    const int shift = (vols_.layout () == VolumeLayout::V114Plus) ? 0 : -8;
    if (vols_.layout () == VolumeLayout::Unknown)
      {
	std::snprintf (tail, sizeof (tail), "chkpt_lsa ?  next_vol ?  (db version unknown)");
      }
    else
      {
	LOG_LSA lsa;
	INT16 nv = 0;
	std::memcpy (&lsa, base + offsetof (DISK_VOLUME_HEADER, chkpt_lsa) + shift, sizeof (lsa));
	std::memcpy (&nv, base + offsetof (DISK_VOLUME_HEADER, next_volid) + shift, sizeof (nv));
	if (vols_.layout () == VolumeLayout::V114Plus && vhdr->storage_format != 0)
	  {
	    std::snprintf (tail, sizeof (tail), "fmt %d(OOS)  chkpt_lsa %lld|%d  next_vol %d",
			   static_cast<int> (vhdr->storage_format),
			   static_cast<long long> (lsa.pageid), static_cast<int> (lsa.offset), static_cast<int> (nv));
	  }
	else
	  {
	    std::snprintf (tail, sizeof (tail), "chkpt_lsa %lld|%d  next_vol %d",
			   static_cast<long long> (lsa.pageid), static_cast<int> (lsa.offset), static_cast<int> (nv));
	  }
      }

    const INT32 rawPurpose = readRawVolPurpose (base);
    std::string purposeStr;
    if (vol.isPurposeUnknown ())
      {
	purposeStr = "unknown";
      }
    else if (rawPurpose == static_cast<INT32> (DB_TEMPORARY_DATA_PURPOSE))
      {
	purposeStr = "TEMP";
      }
    else if (rawPurpose == static_cast<INT32> (DB_PERMANENT_DATA_PURPOSE))
      {
	purposeStr = "PERM";
      }
    else
      {
	purposeStr = "unknown(" + std::to_string (static_cast<int> (rawPurpose)) + ")";
      }

    char out[320];
    std::snprintf (out, sizeof (out),
		   "vhdr p0: iopg %d  %s  sect %dpg  nsect %d/%d(max)  stab p%d x%d  syslast %d  %s  db_created %s",
		   static_cast<int> (vhdr->iopagesize), purposeStr.c_str (),
		   static_cast<int> (vhdr->sect_npgs), static_cast<int> (vhdr->nsect_total),
		   static_cast<int> (vhdr->nsect_max), static_cast<int> (vhdr->stab_first_page),
		   static_cast<int> (vhdr->stab_npages), static_cast<int> (vhdr->sys_lastpage), tail, ts);
    return out;
  }

  std::string RecordInspector::describeSlot (Volume &vol, long page, long slotid, const char *preReadPage)
  {
    char out[256];
    std::vector<char> iopage;
    if (preReadPage != nullptr)
      {
	iopage.assign (preReadPage, preReadPage + static_cast<size_t> (vol.ioPageSize ()));
      }
    else
      {
	iopage.resize (static_cast<size_t> (vol.ioPageSize ()));
	if (!vol.readIoPage (static_cast<PAGEID> (page), iopage.data ()))
	  {
	    std::snprintf (out, sizeof (out), "vol %d \xe2\x80\xba page %ld \xe2\x80\xba read failed",
			   static_cast<int> (vol.volId ()), page);
	    return out;
	  }
      }
    const int prv = userAreaOffset ();
    const auto *pr = reinterpret_cast<const FILEIO_PAGE_RESERVED *> (iopage.data ());
    if (pr->pageid != static_cast<PAGEID> (page) || pr->volid != vol.volId ())
      {
	std::snprintf (out, sizeof (out), "vol %d \xe2\x80\xba page %ld \xe2\x80\xba header ID mismatch (says vol %d page %ld)",
		       static_cast<int> (vol.volId ()), page, static_cast<int> (pr->volid),
		       static_cast<long> (pr->pageid));
	return out;
      }
    if ((pr->pflag & 0x3) != 0)
      {
	std::snprintf (out, sizeof (out), "vol %d \xe2\x80\xba page %ld \xe2\x80\xba slot %ld (TDE encrypted)",
		       static_cast<int> (vol.volId ()), page, slotid);
	return out;
      }
    if (pr->ptype == PAGE_OVERFLOW)
      {
	return formatOvfChunkSummary (inspectOvfPage (vol, page, iopage.data (), true),
				      vol.volId (), page, slotid, false);
      }
    if (!isSlottedDataPage (pr->ptype))
      {
	signed char c0 = -1;
	const std::string ptag = FileTypeInfo::pageTypeTag (pr->ptype, c0);
	std::snprintf (out, sizeof (out), "vol %d \xe2\x80\xba page %ld \xe2\x80\xba %s page (non-slotted)",
		       static_cast<int> (vol.volId ()), page, ptag.c_str ());
	return out;
      }
    const auto *sp = reinterpret_cast<const SPAGE_HEADER *> (iopage.data () + prv);
    const int physMax = vol.userSize () / static_cast<int> (sizeof (SPAGE_SLOT));
    if (sp->num_slots < 0 || sp->num_slots > physMax)
      {
	std::snprintf (out, sizeof (out), "OID %d|%ld|%ld  corrupt SPAGE_HEADER (num_slots=%d)",
		       static_cast<int> (vol.volId ()), page, slotid, static_cast<int> (sp->num_slots));
	return out;
      }
    const int nslots = sp->num_slots;
    if (slotid >= 0 && slotid < nslots)
      {
	const auto *sl = reinterpret_cast<const SPAGE_SLOT *> (iopage.data () + prv + vol.userSize ()
							       - sizeof (SPAGE_SLOT))
			 - slotid;
	static const char *const kTn[8] = {
	  "?", "assign", "home", "newhome", "relocation", "bigone", "markdeleted", "deleted_will_reuse"
	};
	const int tt = (sl->record_type < 8) ? static_cast<int> (sl->record_type) : 0;
	if (sl->offset_to_record == 0)
	  {
	    std::snprintf (out, sizeof (out),
			   "OID %d|%ld|%ld  freed slot  (H=home N=newhome R=relocation B=bigone D=deleted A=assign -=freed)",
			   static_cast<int> (vol.volId ()), page, slotid);
	  }
	else if (isPageOos (pr->ptype) && slotid == 0 && isOosHeaderPage (vol, page))
	  {
	    std::snprintf (out, sizeof (out),
			   "OID %d|%ld|%ld  OOS header (OOS_HDR_STATS)  len %uB  off %uB",
			   static_cast<int> (vol.volId ()), page, slotid,
			   static_cast<unsigned> (sl->record_length), static_cast<unsigned> (sl->offset_to_record));
	  }
	else if (isPageOos (pr->ptype)
		 && sl->record_length >= static_cast<unsigned> (sizeof (OOS_RECORD_HEADER))
		 && static_cast<int> (sl->offset_to_record) + static_cast<int> (sizeof (OOS_RECORD_HEADER)) <= vol.userSize ())
	  {
	    OOS_RECORD_HEADER oh;
	    std::memcpy (&oh, iopage.data () + prv + sl->offset_to_record, sizeof (oh));
	    char nxt[48];
	    if (OID_ISNULL (&oh.next_chunk_oid))
	      {
		std::snprintf (nxt, sizeof (nxt), "next (end)");
	      }
	    else
	      {
		std::snprintf (nxt, sizeof (nxt), "next %d|%d|%d",
			       static_cast<int> (oh.next_chunk_oid.volid),
			       static_cast<int> (oh.next_chunk_oid.pageid),
			       static_cast<int> (oh.next_chunk_oid.slotid));
	      }
	    std::snprintf (out, sizeof (out),
			   "OID %d|%ld|%ld  OOS chunk #%d  total %dB  %s  len %uB  off %uB",
			   static_cast<int> (vol.volId ()), page, slotid, oh.chunk_index, oh.total_data_length, nxt,
			   static_cast<unsigned> (sl->record_length), static_cast<unsigned> (sl->offset_to_record));
	  }
	else if (pr->ptype == PAGE_HEAP
		 && classifyHeapSlot (vol, iopage.data (), static_cast<int> (slotid)) != HeapSlotKind::UserRecord)
	  {
	    const HeapSlotKind kind = classifyHeapSlot (vol, iopage.data (), static_cast<int> (slotid));
	    const char *label = (kind == HeapSlotKind::HeapHdrStats)   ? "heap header (HEAP_HDR_STATS)"
				: (kind == HeapSlotKind::HeapChain)    ? "heap chain (HEAP_CHAIN)"
								       : "bestspace map (HEAP_BSMAP)";
	    std::snprintf (out, sizeof (out), "OID %d|%ld|%ld  %s  len %uB  off %uB",
			   static_cast<int> (vol.volId ()), page, slotid, label,
			   static_cast<unsigned> (sl->record_length), static_cast<unsigned> (sl->offset_to_record));
	  }
	else
	  {
	    const char *oosTag = "";
	    if (pr->ptype == PAGE_HEAP && vol.hasOosStorageFormat () && slotid > 0
		&& (sl->record_type == REC_HOME || sl->record_type == REC_NEWHOME)
		&& sl->record_length >= 8 && static_cast<int> (sl->offset_to_record) + 4 <= vol.userSize ())
	      {
		unsigned int w = 0;
		std::memcpy (&w, iopage.data () + prv + sl->offset_to_record, sizeof (w));
		if (((__builtin_bswap32 (w) >> OR_MVCC_FLAG_SHIFT_BITS) & OR_RECORD_FLAG_HAS_OOS) != 0)
		  {
		    oosTag = " [OOS]";
		  }
	      }
	    std::snprintf (out, sizeof (out),
			   "OID %d|%ld|%ld  %s%s  len %uB  off %uB  (H=home N=newhome R=relocation B=bigone D=deleted A=assign -=freed)",
			   static_cast<int> (vol.volId ()), page, slotid, kTn[tt], oosTag,
			   static_cast<unsigned> (sl->record_length), static_cast<unsigned> (sl->offset_to_record));
	  }
      }
    else
      {
	std::snprintf (out, sizeof (out), "OID %d|%ld|%ld  (beyond num_slots %d)",
		       static_cast<int> (vol.volId ()), page, slotid, nslots);
      }
    return out;
  }

  std::string RecordInspector::describeSlotShort (Volume &vol, long page, long slotid, const char *preReadPage)
  {
    char out[256];
    std::snprintf (out, sizeof (out), "OID %d|%ld|%ld", static_cast<int> (vol.volId ()), page, slotid);
    std::vector<char> iopage;
    if (preReadPage != nullptr)
      {
	iopage.assign (preReadPage, preReadPage + static_cast<size_t> (vol.ioPageSize ()));
      }
    else
      {
	iopage.resize (static_cast<size_t> (vol.ioPageSize ()));
	if (!vol.readIoPage (static_cast<PAGEID> (page), iopage.data ()))
	  {
	    std::snprintf (out, sizeof (out), "OID %d|%ld|%ld\nread failed", static_cast<int> (vol.volId ()), page, slotid);
	    return out;
	  }
      }
    const int prv = userAreaOffset ();
    const auto *pr = reinterpret_cast<const FILEIO_PAGE_RESERVED *> (iopage.data ());
    if (pr->pageid != static_cast<PAGEID> (page) || pr->volid != vol.volId ())
      {
	std::snprintf (out, sizeof (out), "OID %d|%ld|%ld\nheader ID mismatch",
		       static_cast<int> (vol.volId ()), page, slotid);
	return out;
      }
    if ((pr->pflag & 0x3) != 0)
      {
	std::snprintf (out, sizeof (out), "OID %d|%ld|%ld\n(TDE encrypted)", static_cast<int> (vol.volId ()), page, slotid);
	return out;
      }
    if (pr->ptype == PAGE_OVERFLOW)
      {
	return formatOvfChunkSummary (inspectOvfPage (vol, page, iopage.data (), true),
				      vol.volId (), page, slotid, true);
      }
    if (!isSlottedDataPage (pr->ptype))
      {
	signed char c0 = -1;
	const std::string ptag = FileTypeInfo::pageTypeTag (pr->ptype, c0);
	std::snprintf (out, sizeof (out), "vol %d|%ld\n%s (non-slotted)", static_cast<int> (vol.volId ()), page,
		       ptag.c_str ());
	return out;
      }
    const auto *sp = reinterpret_cast<const SPAGE_HEADER *> (iopage.data () + prv);
    const int physMax = vol.userSize () / static_cast<int> (sizeof (SPAGE_SLOT));
    if (sp->num_slots < 0 || sp->num_slots > physMax)
      {
	std::snprintf (out, sizeof (out), "OID %d|%ld|%ld\ncorrupt SPAGE_HEADER",
		       static_cast<int> (vol.volId ()), page, slotid);
	return out;
      }
    const int nslots = sp->num_slots;
    if (slotid < 0 || slotid >= nslots)
      {
	return out;
      }
    const auto *sl = reinterpret_cast<const SPAGE_SLOT *> (iopage.data () + prv + vol.userSize () - sizeof (SPAGE_SLOT))
		     - slotid;
    if (sl->offset_to_record == 0)
      {
	return out;
      }
    if (isPageOos (pr->ptype) && slotid == 0 && isOosHeaderPage (vol, page))
      {
	std::snprintf (out, sizeof (out), "OID %d|%ld|%ld\nOOS header (OOS_HDR_STATS)",
		       static_cast<int> (vol.volId ()), page, slotid);
      }
    else if (isPageOos (pr->ptype)
	     && sl->record_length >= static_cast<unsigned> (sizeof (OOS_RECORD_HEADER))
	&& static_cast<int> (sl->offset_to_record) + static_cast<int> (sizeof (OOS_RECORD_HEADER)) <= vol.userSize ())
      {
	OOS_RECORD_HEADER oh;
	std::memcpy (&oh, iopage.data () + prv + sl->offset_to_record, sizeof (oh));
	char nxt[48];
	if (OID_ISNULL (&oh.next_chunk_oid))
	  {
	    std::snprintf (nxt, sizeof (nxt), "next (end)");
	  }
	else
	  {
	    std::snprintf (nxt, sizeof (nxt), "next %d|%d|%d",
			   static_cast<int> (oh.next_chunk_oid.volid),
			   static_cast<int> (oh.next_chunk_oid.pageid),
			   static_cast<int> (oh.next_chunk_oid.slotid));
	  }
	std::snprintf (out, sizeof (out), "OID %d|%ld|%ld\nOOS chunk #%d  total %dB  %s",
		       static_cast<int> (vol.volId ()), page, slotid,
		       oh.chunk_index, oh.total_data_length, nxt);
      }
    else if (pr->ptype == PAGE_HEAP
	     && classifyHeapSlot (vol, iopage.data (), static_cast<int> (slotid)) != HeapSlotKind::UserRecord)
      {
	const HeapSlotKind kind = classifyHeapSlot (vol, iopage.data (), static_cast<int> (slotid));
	const char *label = (kind == HeapSlotKind::HeapHdrStats)   ? "heap header (HEAP_HDR_STATS)"
			    : (kind == HeapSlotKind::HeapChain)    ? "heap chain (HEAP_CHAIN)"
								   : "bestspace map (HEAP_BSMAP)";
	std::snprintf (out, sizeof (out), "OID %d|%ld|%ld\n%s",
		       static_cast<int> (vol.volId ()), page, slotid, label);
      }
    else if (pr->ptype == PAGE_HEAP && vol.hasOosStorageFormat () && slotid > 0
	     && (sl->record_type == REC_HOME || sl->record_type == REC_NEWHOME)
	     && sl->record_length >= 8 && static_cast<int> (sl->offset_to_record) + 4 <= vol.userSize ())
      {
	unsigned int w = 0;
	std::memcpy (&w, iopage.data () + prv + sl->offset_to_record, sizeof (w));
	if (((__builtin_bswap32 (w) >> OR_MVCC_FLAG_SHIFT_BITS) & OR_RECORD_FLAG_HAS_OOS) != 0)
	  {
	    std::snprintf (out, sizeof (out), "OID %d|%ld|%ld [OOS]",
			   static_cast<int> (vol.volId ()), page, slotid);
	  }
      }
    return out;
  }

  std::string RecordInspector::describeCell (Volume &vol, long perPages, char state, int owner, long p0,
					     long allocPages, const BufferPoolSnapshot &bufmap, bool langKo,
					     int scanPct, unsigned refreshGen, bool ascii, int trackerState,
					     long sweepLeft, const char *preReadPage)
  {
    auto loc = [langKo] (const char *en, const char *ko) { return langKo ? ko : en; };
    char crumb[128];
    std::snprintf (crumb, sizeof (crumb), "vol %d \xe2\x80\xba sect %ld..%ld \xe2\x80\xba page %ld..%ld",
		   static_cast<int> (vol.volId ()), p0 / kSectNPages, (p0 + perPages - 1) / kSectNPages,
		   p0, p0 + perPages - 1);

    std::string out;
    if (state == 'F' && owner >= 0 && owner < files_.count ())
      {
	FileEntry &f = files_[owner];
	const int kind = FileTypeInfo::kindIndex (f.ftype);
	char label[256];

	if (f.ftype == FILE_TEMP || f.ftype == FILE_QUERY_AREA)
	  {
	    const time_t t = static_cast<time_t> (f.timeCreation);
	    struct tm tmv;
	    char when[32] = "?";
	    if (t > 0 && localtime_r (&t, &tmv) != nullptr)
	      {
		std::strftime (when, sizeof (when), "%Y-%m-%d %H:%M:%S", &tmv);
	      }
	    std::snprintf (label, sizeof (label), "%s workspace created %s",
			   FileTypeInfo::fileTypeName (f.ftype), when);
	  }
	else if (OID_ISNULL (&f.classOid))
	  {
	    if (f.ftype == FILE_MULTIPAGE_OBJECT_HEAP)
	      {
		const int ow = findOverflowOwnerFile (owner, refreshGen);
		if (ow >= 0)
		  {
		    const std::string &on = resolveClassName (files_[ow]);
		    std::snprintf (label, sizeof (label), "%s ovf of %s%s",
				   FileTypeInfo::fileTypeName (f.ftype), ansi::kTagH, on.c_str ());
		  }
		else
		  {
		    std::snprintf (label, sizeof (label), "%s (owner unknown)", FileTypeInfo::fileTypeName (f.ftype));
		  }
	      }
	    else
	      {
		std::snprintf (label, sizeof (label), "%s (system file)", FileTypeInfo::fileTypeName (f.ftype));
	      }
	  }
	else
	  {
	    const std::string &name = resolveClassName (f);
	    const int role = FileTypeInfo::objectRole (f.ftype);
	    const char *tag = (f.ftype == FILE_OOS) ? ansi::tagOos (ascii)
			      : (role == 2) ? ansi::tagOvf (ascii)
			      : (kind == 0) ? ansi::kTagH : (kind == 1) ? ansi::kTagI : "";
	    if (name == "?")
	      {
		std::snprintf (label, sizeof (label), "%s%s class(%d|%d|%d)", tag,
			       FileTypeInfo::fileTypeName (f.ftype), static_cast<int> (f.classOid.volid),
			       static_cast<int> (f.classOid.pageid), static_cast<int> (f.classOid.slotid));
	      }
	    else if (kind == 1 && role != 2)
	      {
		const std::string &iname = resolveIndexName (f);
		std::snprintf (label, sizeof (label), "%s%s %s", tag, name.c_str (), iname.c_str ());
	      }
	    else
	      {
		std::snprintf (label, sizeof (label), "%s%s", tag, name.c_str ());
	      }
	  }

	std::string peek;
	bool isFtab = false;
	peekPage (vol, p0, peek, isFtab, (perPages == 1) ? preReadPage : nullptr);
	char cellinfo[64] = "";
	if (allocPages < perPages)
	  {
	    std::snprintf (cellinfo, sizeof (cellinfo), " | cell alloc %ld/%ld", allocPages, perPages);
	  }
	bool unverifiedCell = false;
	const auto &vr = vol.read ();
	const long s0 = p0 / kSectNPages;
	const long s1 = (p0 + perPages - 1) / kSectNPages;
	const long sLim = static_cast<long> (std::min<size_t> (static_cast<size_t> (vol.nSectTotal ()),
								vr.ownerUnverified.size ()));
	for (long s = std::max<long> (0, s0); s <= s1 && s < sLim; s++)
	  {
	    if (vr.ownerUnverified[static_cast<size_t> (s)] != 0)
	      {
		unverifiedCell = true;
		break;
	      }
	  }
	char buf[512];
	std::snprintf (buf, sizeof (buf), "%s \xe2\x80\xba %s\x01%sVFID %d|%d%s | file: %d pages (%d user, %d free)%s%s",
		       crumb, label, isFtab ? "#file-table page " : "",
		       static_cast<int> (f.vfid.volid), static_cast<int> (f.vfid.fileid),
		       peek.c_str (), f.nPageTotal, f.nPageUser, f.nPageFree, cellinfo,
		       unverifiedCell ? " (unverified - header vol skipped)" : "");
	out = buf;
      }
    else if (state == '?')
      {
	if (trackerState < 0 || sweepLeft > 0)
	  {
	    out = std::string (crumb) + " \xe2\x80\xba "
		  + loc ("unknown owner (pass-1 sweep skipped or tracker unreadable; press ! for details)",
			 "\xec\x86\x8c\xec\x9c\xa0\xec\x9e\x90 \xeb\xaf\xb8\xec\x83\x81 (pass-1 \xec\x8a\xa4\xec\x9c\x97 \xec\x83\x9d\xeb\x9e\xb5 \xeb\x98\x90\xeb\x8a\x94 \xed\x8a\xb8\xeb\x9e\x98\xec\xbb\xa4 \xeb\xaf\xb8\xed\x8c\x90\xeb\x8f\x85; ! \xed\x82\xa4\xeb\xa1\x9c \xec\x83\x81\xec\x84\xb8 \xed\x99\x95\xec\x9d\xb8)");
	  }
	else
	  {
	    out = std::string (crumb) + " \xe2\x80\xba "
		  + loc ("unknown owner - usually a transient snapshot skew on a LIVE db: press r, investigate only if it persists",
			 "\xec\x86\x8c\xec\x9c\xa0\xec\x9e\x90 \xeb\xaf\xb8\xec\x83\x81 \xe2\x80\x94 \xeb\x8c\x80\xea\xb0\x9c \xeb\x9d\xbc\xec\x9d\xb4\xeb\xb8\x8c DB\xec\x9d\x98 \xec\x9d\xbc\xec\x8b\x9c\xec\xa0\x81 \xec\x8a\xa4\xeb\x83\x85\xec\x83\xb7 \xec\x8b\x9c\xec\xb0\xa8: r \xec\x83\x88\xeb\xa1\x9c\xea\xb3\xa0\xec\xb9\xa8, \xea\xb7\xb8 \xed\x9b\x84\xec\x97\x90\xeb\x8f\x84 \xeb\x82\xa8\xec\x9c\xbc\xeb\xa9\xb4 \xec\xa0\x90\xea\xb2\x80");
	  }
      }
    else if (state == '~')
      {
	char buf[256];
	std::snprintf (buf, sizeof (buf), "%s \xe2\x80\xba %s (%d%%)", crumb,
		       loc ("not scanned yet (initial scan)", "\xec\x95\x84\xec\xa7\x81 \xec\x8a\xa4\xec\xba\x94 \xec\xa0\x84 (\xec\xb4\x88\xea\xb8\xb0 \xec\x8a\xa4\xec\xba\x94)"),
		       scanPct);
	out = buf;
      }
    else if (state == '#')
      {
	out = std::string (crumb) + " \xe2\x80\xba "
	      + loc ("#volume metadata (header + sector allocation table)",
		     "#\xeb\xb3\xbc\xeb\xa5\xa8 \xeb\xa9\x94\xed\x83\x80\xeb\x8d\xb0\xec\x9d\xb4\xed\x84\xb0 (\xed\x97\xa4\xeb\x8d\x94 + \xec\x84\xb9\xed\x84\xb0 \xec\x98\x88\xec\x95\xbd \xec\x9e\xa5\xeb\xb6\x80)");
      }
    else if (state == '_')
      {
	out = std::string (crumb) + " \xe2\x80\xba "
	      + loc ("reserved but empty (no pages allocated here)",
		     "\xec\x98\x88\xec\x95\xbd\xeb\xa7\x8c \xeb\x90\x98\xea\xb3\xa0 \xeb\xb9\x88 \xea\xb3\xb5\xea\xb0\x84 (\xed\x95\xa0\xeb\x8b\xb9\xeb\x90\x9c \xed\x8e\x98\xec\x9d\xb4\xec\xa7\x80 \xec\x97\x86\xec\x9d\x8c)");
      }
    else if (state == '.')
      {
	out = std::string (crumb) + " \xe2\x80\xba "
	      + loc ("unreserved space", "\xeb\xaf\xb8\xec\x98\x88\xec\x95\xbd \xea\xb3\xb5\xea\xb0\x84");
      }
    else
      {
	out = std::string (crumb) + " \xe2\x80\xba "
	      + loc ("unknown owner (press r; investigate only if it persists)",
		     "\xec\x86\x8c\xec\x9c\xa0\xec\x9e\x90 \xeb\xaf\xb8\xec\x83\x81 (r \xec\x83\x88\xeb\xa1\x9c\xea\xb3\xa0\xec\xb9\xa8, \xea\xb7\xb8 \xed\x9b\x84\xec\x97\x90\xeb\x8f\x84 \xeb\x82\xa8\xec\x9c\xbc\xeb\xa9\xb4 \xec\xa0\x90\xea\xb2\x80)");
      }

    /* Append --bufmap facts right after the 3rd breadcrumb separator. */
    if (bufmap.isEnabled () && bufmap.isLoaded () && vol.bufmap ().available ())
      {
	const long npages = vol.totalPages ();
	if (p0 >= 0 && p0 < npages)
	  {
	    const long pe = (p0 + perPages > npages) ? npages : (p0 + perPages);
	    const auto &bm = vol.bufmap ();
	    const long nb = static_cast<long> (bm.bufPrefix[static_cast<size_t> (pe)])
			    - static_cast<long> (bm.bufPrefix[static_cast<size_t> (p0)]);
	    const long nd = static_cast<long> (bm.dirtyPrefix[static_cast<size_t> (pe)])
			    - static_cast<long> (bm.dirtyPrefix[static_cast<size_t> (p0)]);
	    char tok[64];
	    if (nd > 0)
	      {
		std::snprintf (tok, sizeof (tok), "[buf %ld/%ld UNFLUSHED %ld] ", nb, pe - p0, nd);
	      }
	    else
	      {
		std::snprintf (tok, sizeof (tok), "[buf %ld/%ld] ", nb, pe - p0);
	      }
	    const std::string sep = " \xe2\x80\xba ";
	    size_t pos = 0;
	    int nsep = 0;
	    size_t insertAt = std::string::npos;
	    while ((pos = out.find (sep, pos)) != std::string::npos)
	      {
		pos += sep.size ();
		if (++nsep == 3)
		  {
		    insertAt = pos;
		    break;
		  }
	      }
	    if (insertAt != std::string::npos)
	      {
		out.insert (insertAt, tok);
	      }
	    else
	      {
		out.push_back (' ');
		out.append (tok);
	      }
	  }
      }
    return out;
  }

  ChainWalkResult RecordInspector::walkLogicalHeapChain (FileEntry &heapFile, Volume &displayVol)
  {
    ChainWalkResult res;
    res.volid = displayVol.volId ();
    res.jumpBitmap.assign (static_cast<size_t> (displayVol.nSectTotal ()), 0);

    std::vector<char> iop (static_cast<size_t> (vols_.maxIoPageSize ()));
    const int prv = userAreaOffset ();
    VPID cur;
    cur.pageid = (heapFile.rootPage >= 0) ? heapFile.rootPage : heapFile.vfid.fileid;
    cur.volid = heapFile.vfid.volid;

    long walked = 0, seqn = 0, jumps = 0, maxj = 0, volx = 0;
    std::unordered_set<uint64_t> seen;
    struct timespec t0{};
    clock_gettime (CLOCK_MONOTONIC, &t0);
    while (walked < kChainMaxPages)
      {
	if (walked > 0 && (walked & 31) == 0)
	  {
	    struct timespec tn{};
	    clock_gettime (CLOCK_MONOTONIC, &tn);
	    const long elapsedMs = (tn.tv_sec - t0.tv_sec) * 1000 + (tn.tv_nsec - t0.tv_nsec) / 1000000;
	    if (elapsedMs >= kChainMaxElapsedMs)
	      {
		res.truncated = true;
		break;
	      }
	  }
	Volume *cv = vols_.findByVolId (cur.volid);
	if (cv == nullptr || cur.pageid < 0 || !seen.insert (ovfKey (cur.volid, cur.pageid)).second
	    || !cv->readIoPage (cur.pageid, iop.data ()))
	  {
	    break;
	  }
	const auto *pr = reinterpret_cast<const FILEIO_PAGE_RESERVED *> (iop.data ());
	if (pr->pageid != cur.pageid || pr->volid != cv->volId () || (pr->pflag & 0x3) != 0)
	  {
	    break;
	  }
	const auto *sp = reinterpret_cast<const SPAGE_HEADER *> (iop.data () + prv);
	if (sp->num_slots < 1 || sp->num_slots > cv->userSize () / static_cast<int> (sizeof (SPAGE_SLOT)))
	  {
	    break;
	  }
	const auto *sl = reinterpret_cast<const SPAGE_SLOT *> (iop.data () + prv + cv->userSize () - sizeof (SPAGE_SLOT));
	if (sl->offset_to_record == 0 || sl->record_length < 16 + static_cast<int> (sizeof (VPID))
	    || static_cast<int> (sl->offset_to_record) + 16 + static_cast<int> (sizeof (VPID)) > cv->userSize ())
	  {
	    break;
	  }
	VPID nx;
	std::memcpy (&nx, iop.data () + prv + sl->offset_to_record + 16, sizeof (VPID));
	walked++;
	if (nx.pageid < 0)
	  {
	    break;
	  }
	if (nx.volid == cur.volid && nx.pageid == cur.pageid + 1)
	  {
	    seqn++;
	  }
	else
	  {
	    jumps++;
	    if (nx.volid != cur.volid)
	      {
		volx++;
	      }
	    else
	      {
		const long d9 = std::labs (static_cast<long> (nx.pageid) - static_cast<long> (cur.pageid));
		if (d9 > maxj)
		  {
		    maxj = d9;
		  }
	      }
	    const long sec = cur.pageid / kSectNPages;
	    if (cur.volid == displayVol.volId () && sec >= 0 && static_cast<size_t> (sec) < res.jumpBitmap.size ())
	      {
		res.jumpBitmap[static_cast<size_t> (sec)] |= (static_cast<uint64_t> (1) << (cur.pageid % kSectNPages));
	      }
	  }
	cur = nx;
      }

    if (walked >= kChainMaxPages)
      {
	res.truncated = true;
      }
    const std::string nm = OID_ISNULL (&heapFile.classOid) ? FileTypeInfo::fileTypeName (heapFile.ftype)
							   : resolveClassName (heapFile);
    const long steps = seqn + jumps;
    char buf[256];
    std::snprintf (buf, sizeof (buf),
		   "chain %s: %ld pages walked%s \xc2\xb7 sequential %.1f%% \xc2\xb7 jumps %ld (max %ldp, %ld vol-cross) \xc2\xb7 jump cells = red bg  [p]=off",
		   nm.c_str (), walked, res.truncated ? " (capped)" : "",
		   (steps > 0) ? (100.0 * static_cast<double> (seqn) / static_cast<double> (steps)) : 100.0,
		   jumps, maxj, volx);
    res.summary = buf;
    return res;
  }
} // namespace cub_volmap
