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

#ifndef CUB_VOLMAP_ANALYSIS_DIAGNOSTICS_ENGINE_HPP_
#define CUB_VOLMAP_ANALYSIS_DIAGNOSTICS_ENGINE_HPP_

#include <string>
#include <vector>

#include "core/Options.hpp"
#include "storage/BufferPoolSnapshot.hpp"
#include "storage/FileRegistry.hpp"
#include "storage/RecordInspector.hpp"
#include "storage/VolumeRepository.hpp"

namespace cub_volmap
{
  struct DiagnosticItem
  {
    std::string kind;      // e.g. "idle_over_threshold", "tde_encrypted_pages", ...
    std::string jsonBody;  // complete JSON object string (never truncated)
    std::string humanLine; // human-readable line without leading indent
  };

  struct DiagnosticReport
  {
    std::vector<DiagnosticItem> findings;
    std::vector<DiagnosticItem> notes;
    bool hasIdleOverThreshold = false;

    bool hasFindings () const noexcept { return !findings.empty (); }
    bool shouldExit2 (const Options &opts) const noexcept;
  };

  /* Evaluates integrity findings and informational notes (such as TDE encryption)
   * without fixed-size buffers or truncation risk. */
  class DiagnosticsEngine
  {
    public:
      static DiagnosticReport evaluate (const Options &opts, VolumeRepository &vols, FileRegistry &files,
					const BufferPoolSnapshot &bufmap, RecordInspector &inspector,
					long sweepLeft = 0, long dupSectorClaims = 0, int firstDupVol = -1,
					long firstDupSect = -1);
  };
} // namespace cub_volmap

#endif // CUB_VOLMAP_ANALYSIS_DIAGNOSTICS_ENGINE_HPP_
