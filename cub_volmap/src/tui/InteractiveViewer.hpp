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

#ifndef CUB_VOLMAP_TUI_INTERACTIVE_VIEWER_HPP_
#define CUB_VOLMAP_TUI_INTERACTIVE_VIEWER_HPP_

#include <array>
#include <atomic>
#include <chrono>
#include <string>
#include <vector>

#include "analysis/DiagnosticsEngine.hpp"
#include "core/Options.hpp"
#include "monitor/DiskIoMonitor.hpp"
#include "monitor/ProcessMonitor.hpp"
#include "render/CellModel.hpp"
#include "storage/BufferPoolSnapshot.hpp"
#include "storage/FileDiscovery.hpp"
#include "storage/FileRegistry.hpp"
#include "storage/RecordInspector.hpp"
#include "storage/VolumeRepository.hpp"
#include "tui/DrilldownOverlay.hpp"
#include "tui/FileListOverlay.hpp"
#include "tui/GridWindow.hpp"
#include "tui/PreviewPanel.hpp"
#include "tui/TerminalGuard.hpp"
#include "tui/WorkerPool.hpp"

namespace cub_volmap
{
  /* Interactive full-screen terminal volume browser (-i).
   * Cleanly decomposes layout, map painting, drill-down overlay, file view,
   * mouse/keyboard dispatch, and independent proc-sample / auto-refresh timers. */
  class InteractiveViewer
  {
    public:
      InteractiveViewer (Options &opts, VolumeRepository &vols, FileRegistry &files,
			 FileDiscovery &discovery, BufferPoolSnapshot &bufmap,
			 ProcessMonitor &proc, DiskIoMonitor &io, RecordInspector &inspector);

      bool run ();

    private:
      enum class TickAction
      {
	Continue = 0,
	Repaint,
	Quit
      };

      enum class WakeupAction
      {
	LoopSelect = 0,
	RepaintNow,
	QuitNow,
	ReadStdin
      };

      enum class KeyReadResult
      {
	GotKey = 0,
	Ignore,
	Eof
      };

      struct PollPlan
      {
	bool wantRefresh = false;
	bool wantSample = false;
	bool wantFallbackScan = false;
	int timeoutMs = -1;
      };

      struct KeyContext
      {
	unsigned char ch;
	Volume &vol;
	WorkerPool &workers;
	const TerminalGuard &term;
	long ovPg;
      };

      using KeyHandler = bool (InteractiveViewer::*) (const KeyContext &);

      const char *loc (const char *en, const char *ko) const noexcept { return langKo_ ? ko : en; }

      void computeFrameGeometry (Volume &vol, WorkerPool &workers, int scrCols, int scrRows, bool &fullOut);
      void syncFileView (Volume &vol);
      void updateDrilldownPanels (Volume &vol, WorkerPool &workers, long &ovPgOut, long &ovSdelOut, long &ovSdeadOut);
      void drawFrameBorder (int mapw, bool bottom, const char *lins, const char *lcol, const char *rins) const;
      void drawTopBar (Volume &vol, int scrCols, long res, int64_t alloc, long switches) const;
      void drawMapGrid (Volume &vol);
      void redrawMapRow (int r);
      void restoreExposedOverlayRows (const Volume &vol, const OverlayGeometry &prevGeom, int prevW,
				      const OverlayGeometry &newGeom);
      void drawBottomFrameLine (const Volume &vol) const;
      void drawBottomBorder (const Volume &vol) const;
      void drawStatusBar (const std::string &statusText, int scrCols, int scrRows) const;
      void buildOverlayInfo (Volume &vol, long ovPg, long ovSdel, long ovSdead);

      bool waitAndDispatchInput (Volume &vol, WorkerPool &workers, const TerminalGuard &term,
				 int scrCols, int scrRows, long ovPg);
      bool dispatchKey (unsigned char ch, Volume &vol, WorkerPool &workers, const TerminalGuard &term, long ovPg);
      bool handleEscapeSeq (Volume &vol, WorkerPool &workers, const TerminalGuard &term, long ovPg);
      void handleMouseClick (int mx, int my, Volume &vol, WorkerPool &workers, const TerminalGuard &term, long ovPg,
			     bool &quitOut);
      bool handleRefreshKey (WorkerPool &workers);
      bool tryPendingTempRescan (WorkerPool &workers, bool &volsEmptyOut);
      bool reconcileVolumeIndex (INT16 prevVolId);
      void refreshLiveDiagnostics ();
      bool isHoldGateActive () const noexcept
      {
	return opts_.deep || (autoRefresh_ && (opts_.residency || bufmap_.isEnabled ()));
      }
      void syncHoldGate (WorkerPool &workers);

      /* Escape-sequence & arrow navigation helpers. */
      int readEscapeBytes (const TerminalGuard &term, unsigned char *seq, int cap) const;
      void handleBareEscape ();
      bool handleMouseEscape (const char *seq, Volume &vol, WorkerPool &workers, const TerminalGuard &term,
			      long ovPg);
      void handleArrowInSectorBox (int delta);
      void handleArrowInPageBox (int delta, const Volume &vol);
      void handleArrowInDrilldown (int dx, int dy, const Volume &vol);
      void handleArrowOnMap (int dx, int dy, const Volume &vol);

      /* Data-driven keyboard dispatch table & single-purpose handlers. */
      static const std::array<KeyHandler, 256> &keyTable () noexcept;
      void stepVolume (int delta);
      bool keyQuit (const KeyContext &ctx);
      bool keyNextVolume (const KeyContext &ctx);
      bool keyPrevVolume (const KeyContext &ctx);
      bool keyEscape (const KeyContext &ctx);
      bool keyDrilldownBack (const KeyContext &ctx);
      bool keySpace (const KeyContext &ctx);
      bool keyRefresh (const KeyContext &ctx);
      bool keyAutoRefresh (const KeyContext &ctx);
      bool keyHelp (const KeyContext &ctx);
      bool keyDiagnostics (const KeyContext &ctx);
      bool keyToggleDrilldown (const KeyContext &ctx);
      bool keyPanelPageStep (const KeyContext &ctx);
      bool keyFocusDigit (const KeyContext &ctx);
      int resolveHeapAtSelection (const Volume &vol, long ovPg) const noexcept;
      bool keyChainView (const KeyContext &ctx);
      bool keyFileView (const KeyContext &ctx);
      bool keyToggleAscii (const KeyContext &ctx);
      bool keyToggleLang (const KeyContext &ctx);
      bool keyToggleBufmap (const KeyContext &ctx);
      bool keyToggleCursor (const KeyContext &ctx);
      bool keyToggleResidency (const KeyContext &ctx);

      /* Event loop poll, timer ticks, worker wakeup, and UTF-8 Hangul input helpers. */
      PollPlan computePollPlan (const WorkerPool &workers) const;
      int pollInputFds (WorkerPool &workers, const PollPlan &plan, bool &stdinReadyOut, bool &pipeReadyOut);
      bool sampleMonitorsTick (WorkerPool &workers, std::chrono::steady_clock::time_point tNow);
      TickAction runFallbackScanTick (WorkerPool &workers, std::chrono::steady_clock::time_point tNow);
      TickAction runAutoRefreshTick (Volume &vol, WorkerPool &workers, std::chrono::steady_clock::time_point tNow,
				     bool &repaintOut);
      TickAction handleTimeoutTick (Volume &vol, WorkerPool &workers, const PollPlan &plan);
      void applyWorkerNotice (WorkerPool &workers, WorkerNotice notice);
      WakeupAction handleWorkerWakeup (WorkerPool &workers, bool stdinReady);
      KeyReadResult readKeyByte (const TerminalGuard &term, unsigned char &chOut);

      Options &opts_;
      VolumeRepository &vols_;
      FileRegistry &files_;
      FileDiscovery &discovery_;
      BufferPoolSnapshot &bufmap_;
      ProcessMonitor &proc_;
      DiskIoMonitor &io_;
      RecordInspector &inspector_;

      /* UI preferences. */
      bool langKo_ = false;
      bool asciiFrame_ = false;
      bool cursorBorder_ = false;

      /* Current viewport & cursor state. */
      int vi_ = 0;
      int mapw_ = 80;
      int maph_ = 20;
      long perPages_ = 1;
      int curX_ = 0;
      int curY_ = 0;
      int prevVi_ = -1;
      int prevCx_ = 0;
      int prevCy_ = 0;
      int prevCols_ = 0;
      int prevRows_ = 0;
      bool forceFull_ = true;
      bool autoRefresh_ = false;

      /* Per-cell cached map state for O(1) partial cursor repaints. */
      std::vector<int> cellOwner_;
      std::vector<char> cellState_;
      std::vector<long> cellP0_;
      std::vector<long> cellAlloc_;
      std::vector<std::array<char, kCellStrMax>> cellRender_;
      SgrCellPrinter cellPrinter_;

      /* Highlight & overlay state. */
      HighlightState highlight_;
      int ovWCur_ = kOvPageW;
      int fvW_ = kFvMinW;
      int ovLeftPrev_ = -1;
      OverlayLayout ovLayout_;
      GridWindow sectGrid_{kOvPageW, 2, 0, false};
      GridWindow pageGrid_{kOvPageW, 1, 0, false};
      PreviewPanel sectPanel_;
      PreviewPanel pagePanel_;
      DrilldownOverlay drilldown_;
      OverlayGeometry prevOvGeom_;
      int prevOvW_ = 0;
      FileListOverlay fileList_;

      bool panelOn_ = false;
      bool fileViewOn_ = false;
      bool ovLoading_ = false;
      bool ovPageBufValid_ = false;
      std::vector<char> ovPageBuf_;
      bool skipRedrawOnce_ = false;
      int fvSel_ = 0;
      int fvLastCc_ = -1;
      long fvSyncPg_ = -1;
      bool fvCacheValid_ = false;
      const Volume *fvCacheVol_ = nullptr;
      INT16 fvCacheVolId_ = -1;
      DKNSECTS fvCacheNSect_ = 0;
      int fvCacheFileCount_ = -1;
      unsigned fvCacheRefreshGen_ = 0;
      unsigned fvCacheScanSliceGen_ = 0;
      bool fvCacheScanActive_ = false;

      int ovFocus_ = 0;
      int ovByte_ = 64;
      int ovSlot_ = 0;
      long ovSectOff_ = 0;
      long ovAnchorPg_ = -1;

      int l0Psel_ = -1;
      DKNSECTS l0PselSect_ = static_cast<DKNSECTS> (-1);
      int l0PselCell_ = -1;
      long l0PselPer_ = -1;
      long l0AnchorPg_ = -1;

      std::string status2_;
      std::string ovLive_;
      std::string ovPin_;
      std::string ovHeap_;

      /* Shared worker state & timers. */
      std::atomic<bool> hold_{false};
      bool holdOverride_ = false;
      std::atomic<unsigned> refreshGen_{0};
      unsigned lastOvfRefreshGen_ = 0;
      unsigned lastBufmapRefreshGen_ = 0;
      int residRequestedVi_ = -1;
      DKNSECTS residRequestedNSect_ = 0;
      bool pendingTempRescan_ = false;
      bool permInodeChanged_ = false;
      int lastDiagCount_ = 0;
      std::vector<DiagnosticItem> lastDiagFindings_;
      std::vector<DiagnosticItem> lastDiagNotes_;
      unsigned lastDiagRefreshGen_ = static_cast<unsigned> (-1);
      unsigned lastDiagSliceGen_ = static_cast<unsigned> (-1);
      int lastDiagVolCount_ = -1;
      bool lastDiagScanActive_ = true;
      std::string pendingKeys_;

      /* Double-click tracker. */
      std::chrono::steady_clock::time_point lastClickTime_{};
      int lastClickX_ = -1;
      int lastClickY_ = -1;

      /* Independent monotonic deadlines so frequent poll events cannot starve auto-refresh. */
      std::chrono::steady_clock::time_point nextProcSample_{};
      std::chrono::steady_clock::time_point nextAutoRefresh_{};
      std::chrono::steady_clock::time_point lastWorkerPaint_{};
      std::chrono::steady_clock::time_point lastKeyTime_{};
  };
} // namespace cub_volmap

#endif // CUB_VOLMAP_TUI_INTERACTIVE_VIEWER_HPP_
