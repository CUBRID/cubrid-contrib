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

#ifndef CUB_VOLMAP_STORAGE_VOLUME_REPOSITORY_HPP_
#define CUB_VOLMAP_STORAGE_VOLUME_REPOSITORY_HPP_

#include <memory>
#include <string>
#include <vector>

#include "core/DatabaseConfig.hpp"
#include "core/Options.hpp"
#include "storage/FdCache.hpp"
#include "storage/Volume.hpp"
#include "storage/VolumeLayout.hpp"

namespace cub_volmap
{
  struct SkippedVolume
  {
    std::string path;
    int listedVolId = 0;
    SkipCause cause = SkipCause::Unreadable;
    std::string reason;
    bool fromTempScan = false;
    std::string scanDir;

    const char *causeName () const noexcept;
  };

  /* Owns all opened Volume instances, skipped volume diagnostics, layout metadata,
   * and temp-volume directory scanning. */
  class VolumeRepository
  {
    public:
      VolumeRepository () = default;

      bool resolveAndOpen (const Options &opts);
      bool scanTempVolumes (const VolIdFilter &filter, bool quiet = false);
      bool rescanLiveVolumes (const VolIdFilter &filter, bool quiet, bool &permInodeChangedOut);

      /* Verify every volid requested via -V exists among opened or skipped volumes. */
      bool validateRequestedVolumes (const VolIdFilter &filter) const;

      /* Pin all volume fds open for multi-threaded interactive mode. */
      void pinAllFds ();

      Volume *findByVolId (INT16 volid) noexcept;
      const Volume *findByVolId (INT16 volid) const noexcept;

      int count () const noexcept { return static_cast<int> (vols_.size ()); }
      Volume &at (int index) noexcept { return *vols_[static_cast<size_t> (index)]; }
      const Volume &at (int index) const noexcept { return *vols_[static_cast<size_t> (index)]; }

      int maxIoPageSize () const noexcept;

      const std::vector<SkippedVolume> &skipped () const noexcept { return skipped_; }
      int skippedSelectedCount (const VolIdFilter &filter) const noexcept;

      const std::string &vinfPath () const noexcept { return vinfPath_; }
      const std::string &baseDir () const noexcept { return baseDir_; }
      const std::string &dbName () const noexcept { return dbName_; }
      const std::string &activeLogPath () const noexcept { return activeLogPath_; }
      const std::vector<std::string> &chainNotes () const noexcept { return chainNotes_; }
      const std::string &tempPath () const noexcept { return tempPath_; }
      VolumeLayout layout () const noexcept { return layout_; }
      const LogHeaderInfo &logInfo () const noexcept { return logInfo_; }
      const VersionMatch &versionMatch () const noexcept { return versionMatch_; }
      bool hasUnsupportedVersion () const noexcept;
      bool hasUnsupportedSelected (const VolIdFilter &filter) const noexcept;
      bool unsupportedInfoSelected (const VolIdFilter &filter, std::string &detectedOut,
				    std::string &appliedSpecOut) const;
      std::string unsupportedBanner () const;
      std::string unsupportedBannerSelected (const VolIdFilter &filter) const;

      void warnIfUnsupported () const;
      void warnIfUnsupported (const VolIdFilter &filter) const;

      FdCache &fdCache () noexcept { return fdCache_; }
      int fdPinOverflowCount () const noexcept { return fdCache_.pinOverflowCount (); }

    private:
      bool openVolume (const std::string &path, OpenError &errOut, bool quiet = false, bool fromVinf = false,
		       int expectedVolId = -1);
      bool scanTempDir (const std::string &dir, const std::string &prefix, const VolIdFilter &filter, bool quiet);
      void eraseNonTempSkip (int volid);
      void recordNonTempSkip (const SkippedVolume &sk);
      void eraseChainNotesForVol (int volid);
      void appendChainNoteUnique (const std::string &note);
      void walkNoVinfChain (Volume *lastPerm, const VolIdFilter *filter, bool quiet, bool &changedOut);

      FdCache fdCache_;
      std::vector<std::unique_ptr<Volume>> vols_;
      std::vector<SkippedVolume> skipped_;

      std::string vinfPath_;
      std::string baseDir_;
      std::string dbName_;
      std::string activeLogPath_;
      std::vector<std::string> chainNotes_;
      std::string tempPath_;
      VolumeLayout layout_ = VolumeLayout::Unknown;
      LogHeaderInfo logInfo_;
      VersionMatch versionMatch_;
      bool singleVolumeMode_ = false;
      bool volLimitWarned_ = false;
  };
} // namespace cub_volmap

#endif // CUB_VOLMAP_STORAGE_VOLUME_REPOSITORY_HPP_
