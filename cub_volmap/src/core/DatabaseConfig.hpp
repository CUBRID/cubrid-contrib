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

#ifndef CUB_VOLMAP_CORE_DATABASE_CONFIG_HPP_
#define CUB_VOLMAP_CORE_DATABASE_CONFIG_HPP_

#include <cstdint>
#include <string>
#include <vector>

namespace cub_volmap
{
  struct VinfEntry
  {
    int volid = 0;
    std::string path;
  };

  struct ActiveLogLsaSnapshot
  {
    bool valid = false;
    uint64_t appendLsa = 0;
    uint64_t chkptLsa = 0;
    uint64_t mvccNextId = 0;

    bool operator== (const ActiveLogLsaSnapshot &o) const noexcept
    {
      return valid && o.valid && appendLsa == o.appendLsa && chkptLsa == o.chkptLsa && mvccNextId == o.mvccNextId;
    }
  };

  struct LogHeaderInfo
  {
    std::string release;
    int shutdownState = -1; // 1 clean, 0 not_clean, -1 unknown
    bool found = false;
    bool verified = false; // true when iop/logp/shutdown fields after release validated

    const char *shutdownName () const noexcept;
  };

  enum class ResolvedInputKind
  {
    None = 0,
    Vinf,
    VolumeFile
  };

  struct ResolvedInput
  {
    ResolvedInputKind kind = ResolvedInputKind::None;
    std::string path;
    std::string dbName;
  };

  /* Resolves databases.txt, _vinf volume tables, cubrid.conf temp_volume_path, and active log header. */
  class DatabaseConfig
  {
    public:
      static bool resolveInput (const std::string &arg, ResolvedInput &out);
      static bool readVinfEntries (const std::string &vinfPath, std::vector<VinfEntry> &entriesOut,
				   bool quiet = false);
      static bool findPathInVinf (const std::string &vinfPath, int wantVolId, std::string &pathOut);
      static bool readTempVolumePath (const std::string &dbName, std::string &pathOut);
      static bool readTdeKeysFilePath (const std::string &dbName, std::string &pathOut);
      static bool readHaCopyLogBase (const std::string &dbName, std::string &pathOut);
      static LogHeaderInfo readActiveLogHeaderFromPath (const std::string &lgatPath);
      static LogHeaderInfo readActiveLogHeader (const std::string &vinfPath);
      static bool readActiveLogLsa (const std::string &lgatPath, ActiveLogLsaSnapshot &out);
  };
} // namespace cub_volmap

#endif // CUB_VOLMAP_CORE_DATABASE_CONFIG_HPP_
