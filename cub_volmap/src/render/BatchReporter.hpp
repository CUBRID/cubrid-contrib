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

namespace cub_volmap
{
  /* Renders human-readable ANSI or --plain volume maps, BY KIND summary,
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
