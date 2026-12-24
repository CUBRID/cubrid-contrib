# 사용법 (Usage)

## 1. 옵션 레퍼런스

```
cub_volmap [옵션] <database-name | vinf-path | volume-file>

위치 인자 해석 순서:
  a. `/` 가 포함된 경로이거나, `/` 가 없더라도 현재 디렉터리의 `<인자>` 파일 내용이
     `<volid> <path>` 형식의 vinf 텍스트인 경우:
     - 존재하는 일반 파일만 열며, `<volid> <path>` 텍스트면 vinf 파일, 그 외에는 볼륨 파일로 간주해
       페이지 0 을 `VolumeLayoutDetector::probeVolume` 과 `Volume::openAndParse` 경로로 검증한다
       (별도 매직 검사 없음).
     - `/` 가 포함된 경로가 없거나 일반 파일이 아니면 DB 이름 탐색으로 넘어가지 않고 즉시 오류와 함께
       종료코드 1 로 종료한다.
  b. 그 외(`/` 없고 내용이 vinf 가 아닌 인자)는 DB 이름으로 보고 다음 순서를 모두 확인해, 동일 DB
     중복(`sameFileEntity` · `vinfContainsFile`)을 합친 뒤 2개 이상 맞으면 후보를 나열
     (`databases.txt` 등록 여부·실행 중인 서버 PID 확인 시 병기)하고 실제 후보 경로(예: ./<name> 또는 ./<name>_vinf)나 전체 경로를
     지정하라는 안내와 함께 자동 선택 없이 종료코드 1 로 종료한다. 하나도 없으면 시도한 경로(환경 변수
     미설정·`databases.txt` 열기 실패 사유 포함)를 전부 나열하고 종료코드 1 로 종료한다:
       1) `$CUBRID_DATABASES/databases.txt`
       2) `$CUBRID/databases/databases.txt`
       3) `./<name>_vinf`
       4) ./<name> (페이지 0 이 유효한 볼륨 파일인 경우; 파일이 있으나 헤더가 인식되지 않으면 tried: 목록에 사유와 ./<name> 직접 지정 안내를 표시)
  c. vinf 없이 볼륨 파일로 열었을 때 영구 볼륨은 페이지 0 의 `DISK_VOLUME_HEADER.next_volid` 와
     `offset_to_next_vol_fullname`(`var_fields`) 체인으로 잇는다(10.1~11.3 의 8바이트 시프트는
     `probeVolCreation` 방식 재사용).
     - `next_vol_fullname` 경로에 파일이 없거나, 열린 파일이 헤더 경로와 다른 디렉터리에 복사된
       경우(`isVolumeRelocated()`) 그 basename 을 입력 파일 디렉터리에서 우선 찾는다(발견 시 basename
       대체 사실을 헤더에 표시 — 복사본이 원본 DB 볼륨을 섞지 않음). 그래도 없으면 그 지점에서 끊고 헤더에
       `chain broken at vol N: <path>` 를 표시하며, `SKIPPED VOLUMES` / JSON `skipped_volumes` 에도 기록해
       종료코드 3(체인 볼륨 헤더 손상 + `--check` 면 2, `-V` 로 열린 볼륨만 선택하면 제외)을 낸다.
     - 입력 파일의 `volid` 가 0 이 아니면 `vol_fullname` 에서 `_xNNN` 을 떼어 같은 디렉터리의
       볼륨 0 을 찾고 체인이 입력 볼륨에 닿는지 검증한다. 닿지 않으면 입력 볼륨 1개만 열고
       헤더에 `single volume (vol 0 not found)` 를 적으며, `SKIPPED VOLUMES` / JSON `skipped_volumes` 에도 기록해
       종료코드 3(`-V` 로 열린 볼륨만 선택하면 제외)을 낸다.
     - 임시 볼륨은 기존 `scanTempVolumes` 디렉터리 탐색으로 포함하고, DB 이름은 볼륨 0 의
       `vol_fullname` basename 으로 정한다(`rescanLiveVolumes` 도 vinf 없으면 동일 체인 사용).
  d. vinf 가 없을 때 `_lgat` 는 `<볼륨0 디렉터리>/<db>_lgat` 에서 찾고, 없으면
     `log: unavailable (no vinf, no _lgat)` 로 적는다.
```

```
  -w, --width=N        그리드 가로 칸 (배치 출력용; 기본 자동, 최대 240, 8칸 단위 스냅)
  -r, --rows=N         볼륨당 줄 수 (배치 출력용; 기본 20, 범위 1..64)
      --wide           136칸 고정 (140을 8칸 스냅한 값; 파이프·파일 출력용, -w 미지정 시 적용)
```

> `-w`·`-r`·`--wide` 는 배치 출력을 위한 것이다. 인터랙티브(`-i`)에서 함께 주더라도
> 오류로 막지는 않으며, 화면 크기에 맞춘 자동 배치가 우선한다. 반대로 배치 전용 출력·검사 옵션인
> `-o`/`--output-file`·`--format=json`·`--check`·`--warn-idle` 을 `-i` 와 함께 주면 오류를 출력하고 종료코드 1 로 종료한다(`-i --deep` 은 L0 del/dead 집계를 위해 허용).

```
  -V, --volume=N[,N]   지정 볼륨만 출력. 볼륨별 소견(findings)과 --check/--warn-idle 종료코드, 범위 밖 버전 경고(`WARNING`/`warning:`/`notes[]`/`-i` 배너)·종료코드 3 도 지정 볼륨 기준
                       (전역 탐색 소견인 duplicate_sector_owner · file_limit_exceeded 및 stale_file_entry 검사는 DB 전체에 범위 밖 볼륨이 있으면 계속 건너뜀).
                       숫자가 아니거나 존재하지 않는 volid 를 주면 오류 메시지와 함께 종료코드 1
  -f, --full           1칸=1페이지(16KB), 줄 수 무제한
  -m, --residency      배경색 = OS 페이지캐시 상주 (mmap+mincore). 볼륨 파일의 소유자·쓰기 권한자·root 가 아니면
                       커널이 mincore 에 가짜 값(전부 상주)을 주므로 "resident unknown" 으로 표시한다 (`--format=json` 에서는 지원되지 않아 stderr 로 스킵 안내)
  -B, --bufmap=FILE    (선택) 배경색 = cub_server 버퍼풀 상주(청록)/미반영(자주: dirty 또는 flushing) — `cub_top --bcb-dump FILE` 스냅샷 필요(`cub_top` 은 PR #7 미병합 상태, 없어도 나머지 기능은 모두 독립 동작).
                       인터랙티브는 b 토글, 틱(--tick)·r 마다 파일 변경 시 자동 재읽기(파일 삭제 시 `ENOENT` 를 감지해 잔존 오버레이 제거, 읽기 후 `POSIX_FADV_DONTNEED` 로 OS 캐시 오염 최소화, 볼륨 확장 시 자동 재매핑, 스캔·새로고침 완료 시 freed 재계산; 초기 스캔 중엔 freed 숨김).
                       db 이름 불일치 스냅샷은 거부(DB 이름·`<db>_vinf`·볼륨 파일 직접 지정 어느 쪽이든 확정한 DB 이름으로 대조)
      --deep           전수 스캔: 레코드 밀도·포워딩 비율 (+ TUI 패널 L0 del/dead 집계).
      --io-limit=MB/S  `--deep` 및 TUI 점진 스캔 자체 읽기 대역폭 상한 (기본 `0` = 무제한; 운영 중 DB 에서 켤 때 지정).
                       예약 공간 전체를 읽으므로 운영 중 I/O 에 영향을 줄 수 있다 — 조사할 볼륨만 -V 로 좁힐 수 있다.
                       `256MB` 창 `mmap` 과 **섹터 읽기 직전마다** `[섹터+readahead]` 범위의 `mincore` 를 재스냅샷해
                       원래 캐시에 없던 OS 페이지만 바로 `FADV_DONTNEED` 로 반납한다(장시간 스캔 중 서버가 올린 페이지 보호).
                       실행 중 500ms 마다 서버 I/O 를 재샘플해 busy 시 읽기 상한을 `max(5, limit/4)` 로 낮추며,
                       배치 `--deep` 은 `SIGINT`/`SIGTERM` 수신 시 즉시 중단하고 종료코드 `130`/`143` 으로 끝난다.
                       mincore 를 믿을 수 없는 계정(소유자·쓰기 권한자·root 가 아님)에서는 반납 대상을 가릴 수 없어
                       거부한다(종료코드 1) — DB 소유 계정으로 실행
      --check          무결성 소견(findings) 리포트 — 소견 존재 시 종료코드 2
      --format=json    JSON 출력 (schema_version=1, volumes/files/findings/notes + discovery/server/maintenance/disk/chain_notes; `--deep`·`-m` 메트릭은 스키마에 없어 스캔을 건너뛰며 stderr 로 스킵 안내, `-B` 로드 실패도 stderr 출력)
      --full-sweep     소유자 미상 섹터 전부의 전 페이지를 본다. 지정하지 않아도 1차 탐색 뒤 소유자 미상 섹터가
                       256개 이하면 그 섹터들의 전 페이지를 자동으로 본다(16KB 페이지에서 최대 256MB 읽기).
                       넘으면 자동으로 보지 않고 stderr 에 개수를 알린다
      --no-tracker     엔진의 파일 트래커를 읽지 않는다. 기본은 트래커(볼륨 0 헤더 → 부트 힙 → trk_vfid → 트래커
                       페이지)로 파일 목록을 먼저 얻고, 어느 파일도 소유하지 않는 섹터만 첫 페이지를 프로브한다.
                       이 옵션은 모든 예약 섹터의 첫 페이지를 프로브하는 첫 페이지 프로브 방식이며, 두 방식의 결과 대조용이다
      --plain          ANSI 없이 ASCII
      --tick=SEC       인터랙티브 자동 새로고침 주기 (기본 2초, 범위 1..3600)
      --warn-idle=PCT  영구 볼륨 idle 공간이 PCT%(1..100) 이상이면 idle_over_threshold 소견으로 보고 — 종료코드 2
                       (temp 볼륨 제외. --check 없이 단독 지정 시 idle_over_threshold 만 종료코드 2 를 유발;
                       --check 와 함께 주면 모든 소견이 종료코드 2. 범위 밖·비숫자 값은 종료코드 1)
      --temp-path=DIR  temp 볼륨을 이 디렉터리에서도 찾는다 (기본: cubrid.conf 의 temp_volume_path, 없으면 DB 디렉터리)
      --version        도구 버전과 빌드에 쓰인 엔진 헤더 출처(커밋 해시·버전·경로) 출력
  -h, --help           도움말
  -o, --output-file=F  파일 저장 (자동 plain; DB 열기·`-V`·탐색·`--deep` 검증 성공 뒤 `O_TRUNC` 없이 열어 `fstat` 재검증 후 일반 파일만 절단한다.
                       거부 조건(모두 종료코드 1, 기존 파일 미절단·미생성):
                       ① `-V` 필터와 무관하게 DB 에 속한 파일·예약 파일명(볼륨·`_vinf`·`_bkvinf`·`_lginf`·`_lgat`·`_dwb`·`_lgar*`·`_t<숫자>`·`_x<숫자>`·`_keys`·`_bk<숫자>*`·`*__lock`, 대소문자 무시) — `baseDir`·분리 로그 디렉터리·`temp_volume_path`/`--temp-path`·`tde_keys_file_path`·`ha_copy_log_base/<db>_*` 포함
                       ② 입력 인자·`-B` 스냅샷·`databases.txt` 와 같은 `(dev, ino)` (상대경로·심볼릭/하드 링크·부모 디렉터리 링크·댕글링 링크 대상 포함)
                       ③ 블록 장치, 디렉터리, 빈 경로, 끝의 `/`
                       ④ 보호 대상 `vinf` 읽기 실패 또는 비-권한 디렉터리/`stat` 실패(fail-closed). 단, 목록/stat 이 `EACCES`/`EPERM` 인 보호 디렉터리가 있을 때는 (a) 심볼릭 링크를 모두 푼 출력 부모 디렉터리가 어떤 보호 디렉터리도 아니고(목록 미확인 보호 디렉터리 안으로의 출력은 파일명과 무관하게 전부 거부), (b) 기존 출력 파일이 있으면 링크 수가 1(`st_nlink == 1`)이며, (c) 열어 둔 볼륨·`_vinf`·`_lgat` 장치·inode 대조를 모두 통과하는 경우에만 미확인 디렉터리 경고와 함께 `-o` 를 허용한다.
                       오류 문구 예: `volmap: refusing to overwrite input/database file ...`, `volmap: refusing to overwrite/create database file ... in protected directory ...`, `volmap: refusing to write output '...' inside protected directory '...' (protected directory listing incomplete)`, `volmap: refusing to overwrite hard-linked output file ...`, `volmap: refusing to write output to block device ...`.
                       문자 장치(`/dev/null`, `/dev/stdout`)와 FIFO(파이프)는 절단 없이 허용. 쓰기·플러시·닫기 실패 시 종료코드 1)
  -i, --interactive    전체화면 브라우저
```

용어: **idle** = reserved − allocated 페이지(예약만 하고 아직 쓰지 않은 공간),
**owner switches** = 지도에서 톤이 반전된 횟수 = 파일 교대 배치(조각화) 지표.
소형 DB에서는 파일이 1MB 섹터 단위로 올림 예약되므로 idle%가 높게 나오는 것이 정상이다
(상단 요약에 자동 안내가 붙는다).

`database-name`은 `$CUBRID_DATABASES/databases.txt` → `$CUBRID/databases/databases.txt` → `./<name>_vinf` → `./<name>` 순으로 해석하며, 존재하는 파일(`*_vinf` 또는 볼륨 파일 직접 지정)을 넘기면 내용으로 vinf/볼륨을 자동 판별한다. 임시 볼륨(`<db>_t<N>`)은 자동 포함된다.
배치 모드에서는 셀(1칸) 크기가 항상 **섹터(64페이지=1MB)의 정수배로 스냅**되어 1.0MB/4.0MB처럼 딱 떨어진다(`-f` 페이지 모드 제외). `-w`/`-r`/`--wide`는 배치 출력 전용이며, 인터랙티브(`-i`)는 터미널 크기를 실시간 감지해 16페이지(`256KB`) 단위로 스냅하고 64배수가 아닐 때는 `~N sect` 형태로 표시한다. `-i` 에서 열린 볼륨(또는 `-V` 선택 볼륨 중 열린 것)이 없으면 종료코드 3 으로 종료한다.

## 2. 인터랙티브 모드 (-i)

하단 키 목록은
`[sp/rtn/tab]drill-down [1-3]box [f]iles [bksp]up [<>]volfile [r]efresh [a]uto [m]resid [!]diag [l]한글 [h]elp [q]uit` 순이다
(`b` = 버퍼풀 층 토글 `--bufmap` 지정 시, `p` = 논리 체인 뷰, `c` = 커서 스타일 토글, `g` = ASCII 테두리·배지 — 키바에는 안 나오지만 동작한다).

`[r]` 와 자동 새로고침(`a`)은 지도를 다시 읽을 뿐 아니라 **라이브 볼륨 목록(`rescanLiveVolumes`)도 재스캔**한다: `_vinf` 에 `addvoldb` 등으로 새로 추가된 영구 볼륨(vinf 미지정 시 볼륨 헤더 체인의 새 `next_volid` 포함)과 쿼리 spill 용 temp 볼륨(`<db>_t<NNNNN>`)을 즉시 목록에 반영하고, 이전에 실패해 스킵된 영구 볼륨이 복구되면 스킵·진단 항목을 자동 제거하며, 사라진 temp 볼륨을 제거하고 기존 영구 볼륨의 inode 변경 시 재시작 권고 경고를 띄운다. `DiskIoMonitor` 와 `ProcessMonitor::scan` 은 `gateActive` 와 무관하게 상시 실행(활성 1초/유휴 3초)되며, `gateActive` 는 보류(`hold_`) 일시정지만 제어한다(`a`·`m`·`b` 토글 시 즉시 1회 재판정해 헤더의 `server: ...` / 유틸리티 또는 `⏸ ... paused` 에 반영). `⚠ N [!]` 진단 배지는 초기 스캔 완료 후 및 새로고침·볼륨 목록 변경·볼륨 전환 시(`refreshLiveDiagnostics()`) 갱신된다.

### 옆에서 도는 것의 감지 (/proc 만 읽는다)

서버에는 아무것도 묻지 않고, 리눅스가 공개하는 두 가지 — 프로세스 명령줄과 소켓 표 — 로
이 DB 옆에서 무엇이 도는지 본다. 결과는 배치 출력 머리(`server:`·`maintenance:`·`disk:` 줄)와
JSON(`server`·`maintenance`·`disk`)에 적히고, 인터랙티브에서는 2행 헤더에 표시된다.

| 신호 | 어떻게 아는가 | 인터랙티브·게이트 동작 |
|---|---|---|
| 보류 게이트 (`gateActive`) | `gateActive = deep \|\| (autoRefresh && (residency \|\| bufmap))` — 스캔·새로고침 일시정지(`hold_`)만 `gateActive` 일 때 동작하며, `ProcessMonitor::scan`·`DiskIoMonitor` 는 상시 실행된다(활성 1초/유휴 3초). `a`·`m`·`b` 토글 시 즉시 1회 재판정 | 게이트가 꺼져 있어도 `server:` 와 실행 중 유틸리티를 헤더에 표시하되, 스캔을 멈추지 않고 `⏸ ... paused` 로 전환하지 않는다. 배치 `--deep` 은 보류 사유가 있으면 stderr 경고 후 deep 스캔을 건너뛴다 |
| 유틸리티 실행 중 (`backupdb`·`restoredb`·`checkdb`·`compactdb`·`vacuumdb`·`loaddb`·`unloaddb`·`addvoldb`·`optimizedb`·`copydb`·`deletedb`·`renamedb`·`diagdb`) | `cubrid`/`cub_admin <유틸> … <db>` 명령줄(각 유틸리티가 값을 받는 옵션의 인자만 건너뛰고 위치 인자가 DB 이름과 정확히 일치하거나 `<db>@<host>` 형태일 때만 매칭 — 예: `loaddb -u demodb otherdb` 오탐 방지, `compactdb -d demodb`·`restoredb -p demodb`·`checkdb demodb@localhost` 감지). 어느 계정이든 읽을 수 있다. 엔진은 "백업 중"을 메모리에만 두고 로그 헤더에 적지 않으므로 이 프로세스가 서버 밖의 유일한 표시다 | `gateActive` 일 때 헤더에 `⏸ backupdb running (pid, 경과) - scan/refresh paused, r = continue` 를 띄우고 초기 스캔과 자동 새로고침을 멈춘다. `r` 을 누르면 그 실행이 끝날 때까지 무시하고 계속한다. 끝나면 1초 안에 알아채고 스스로 재개한다 |
| 서버 마스터 미등록 | `cub_server <db>` 프로세스는 있는데 `/proc/net/unix` 에 그 pid 의 `cubrid_tcp_setup_server<pid>` 가 없다. 서버는 `boot_restart_server`(재시작 복구 포함)를 마친 뒤에야 `css_init` 으로 마스터에 등록하고 이 소켓을 열며, 파일은 지워지지만 이름은 서버가 사는 동안 소켓 표에 남는다. **11.1 이상만** — 그 전 릴리스는 이 소켓 이름이 임시 난수(CBRD-23914 이전)라 등록을 볼 수 없다. 로그의 릴리스가 11.1 미만이면 이 판정을 쓰지 않고 `running, unverified` 로 적으며 멈추지 않는다(`/proc/net/unix` 를 읽을 수 없는 환경에서도 `running, unverified` 로 처리해 오탐 일시정지를 막는다) | `gateActive` 일 때만 `⏸ cub_server not registered with cub_master (recovering, or master not running)` 로 멈춘다 (마스터 없이 뜬 고아 서버도 동일) |
| 서버가 DB 를 열고 있는가 | 액티브 로그(`_lgat`)의 fcntl 쓰기 락을 `F_GETLK` 로 본다 — 락을 잡지 않고 보유자 pid 만 돌려준다. 같은 이름의 `cub_server` 가 여럿일 때는 이 PID 와 일치하는 서버만 선택한다. `_lgat` 이 잠겨 있지 않지만(`file_lock=no` 등) 동명 `cub_server` 후보가 있으면 `/proc/<pid>/fd` 의 장치·inode 를 `_lgat` 과 대조해 일치하는 프로세스만 귀속하며, 권한 부족(`EACCES`/`EPERM`)으로 대조할 수 없으면 `not_running` 대신 `unknown` 으로 표시한다(오프라인 사본은 여전히 `not_running`). 모든 릴리스가 로그 초기화 때(복구보다 먼저) 락을 잡으므로 기동·복구·실행 중 어느 단계인지는 가리지 않는다 | `server:` 줄과 JSON `log_lock_pid` |
| 서버 상태 | `server:` 줄의 상태는 `running`(등록 확인) / `not_registered`(마스터 미등록 — 복구 중이거나 마스터 미실행) / `running_unverified`(11.1 미만 또는 `/proc/net/unix` 읽기 불가) / `not_running` / `unknown`(`/proc` 읽기 불가 또는 비-root 환경의 `hidepid=1`/`2`·권한 제한으로 `cub_server` 미발견 또는 `/proc/<pid>/fd` 대조 불가 시). 프로세스가 없을 때는 로그 헤더의 `is_shutdown` 으로 정상 종료와 복구 전을 덧붙인다 | `server:` 줄, JSON `server.state`·`server.state_detail` |
| 디스크 혼잡 | `-V` 로 선택한 첫 볼륨(미지정 시 볼륨 0)이 놓인 블록 장치의 `/proc/diskstats`(누구나 읽음; `realpath()` + 최상위 마운트 판별): 1초 간격 표본으로 busy%(요청이 걸려 있던 시간 비율)·처리량. 서버 자신의 I/O 는 `/proc/<cub_server pid>/io` 를 읽을 수 있는 계정(소유자·root)에서만. 읽기 오류 시 혼잡 상태를 초기화하며 일시 오류는 다음 주기에 자동 복구한다 | `isBusy()` 는 `/proc/<pid>/io` 판독 가능 시 **서버 I/O ≥ `10 MB/s`** 기준(미판독+서버 실행 중일 때만 장치 `util ≥ 80%` 폴백, 서버 미실행 시 `false`). busy 시 헤더에 `disk sdb busy 97%`(블록 장치 미확인 시 `server X.X MB/s busy`)를 띄우고 점진 스캔 슬라이스를 `1024`→`128` 섹터(프리페치 0, `--io-limit` 적용, 200ms 쉼)로 줄이며 자동 새로고침 틱도 양보한다 |

이 신호들은 정보일 뿐 인증된 것이 아니다. 같은 호스트의 어느 계정이든 `cub_server <db>` 같은 명령줄이나 그 소켓 이름을 흉내 낼 수 있고, 그러면 표시와 멈춤이 따라간다(`r` 로 넘어가면 된다). 메모리나 파일에는 영향이 없다.

멈춤은 사용자의 결정을 대신하지 않는다. 사실을 헤더에 보이고 기본값을 "기다림"으로 둘 뿐이며,
`r` 한 번으로 계속할 수 있다. `--deep` 을 제외한 배치 실행은 한 번 읽고 끝나므로 멈추지 않고 머리에 적기만 한다(`--deep` 은 보류 사유가 있으면 stderr 경고 후 스킵).

**감지하지 못하는 것** — 그래서 주장하지 않는 것:

- 11.1 미만 서버의 기동·복구 중과 실행 중의 구분. 등록 소켓에 pid 가 없어 볼 수 없고, 로그 락은 복구 전에 잡히므로 단계를 가리지 못한다.
- 서버가 스스로 하는 일: vacuum, 체크포인트, 더티 페이지 플러시. 디스크 혼잡으로만 간접적으로 보인다.
- 다른 호스트에서 도는 백업·유틸리티(공유 스토리지, HA). 이 호스트의 `/proc` 에 없다.
- `/proc` 이 `hidepid=1`/`2` 또는 권한 제한으로 마운트된 비-root 환경에서 다른 계정의 `cub_server` 를 찾지 못하면 `server:` 줄과 JSON `server.state` 를 `unknown` 으로 구분한다(`holdReason()`·`--deep` 스킵·종료코드는 변하지 않음).
- 컨테이너 안에서 `/proc/diskstats` 는 호스트 전체 값이다. 볼륨이 놓인 디스크의 혼잡이라는 점은 같다.
- 오버레이 같은 가상 파일시스템 위의 볼륨은 블록 장치(`device`/`busy_pct`/`mb_s`)를 찾지 못하지만, `/proc/<cub_server pid>/io` 를 읽을 수 있으면 배치 `disk: unavailable; cub_server X.X MB/s` 및 JSON `{"device": null, "busy_pct": null, "mb_s": null, "server_mb_s": X.X}` 로 서버 I/O 는 계속 표시한다(읽을 수 없으면 `disk:` 줄 생략 / JSON `null`).
- 유틸리티가 어느 단계에 있는지(백업의 진행률 등). 프로세스의 존재와 경과 시간만 안다.

화면: 1행 범례 / 2행 `[n/N]` 볼륨 헤더 / 3행 공백 / 4행~ **라운드 프레임 지도** — 상단 테두리 우측에 할당 통계(pages/idle/owner switches), 하단 테두리 우측에 볼륨 파일 경로가 inset으로 / 하단 인스펙션 2줄 + 키 목록 /
하단 상태바 3줄. 한 볼륨 = 한 화면.

점진 스캔 순서: **보고 있는 볼륨 → 나머지는 양끝 교차**(첫 볼륨, 마지막 볼륨, 둘째, 뒤에서 둘째, …).
최신 데이터가 몰리는 마지막 볼륨이 두 번째로 완성되므로 `>`로 끝 볼륨에 바로 가도 곧 채워진다.
볼륨 내부는 순차 유지(리드어헤드 run 병합 효율, `mincore` 신뢰 계정에서만 `POSIX_FADV_WILLNEED` 선행창 0패스 최대 32섹터·1패스 최대 2섹터를 쓰고 프로브 직후 콜드 페이지만 `FADV_DONTNEED` 반납; 미신뢰 계정이나 디스크 busy 시 둘 다 생략).

**3스레드 구조**: 스캔·새로고침(r/자동)·상주 재읽기는 배치 워커에서, 콜드 섹터의 오버레이 1MB
읽기는 저지연 워커의 캐시 워밍으로 돈다 — 콜드 디스크에서도 키 입력·화면은 수십 ms 안에
반응한다(콜드 새로고침 중에도 ≤0.1s 실측). 드릴다운은 워밍이 15ms 안에 끝나지 않으면 UI 스레드에서
디스크를 읽지 않고 `loading...` 상태를 먼저 그리며, 완료된 페이지 버퍼는 패널·슬롯·인스펙터가 공유한다.
SGR 마우스 릴리스(`'m'`) 이벤트는 재그리기를 건너뛰며, OVF 체인 동기 스캔은 `64` 페이지/`10ms` 로 상한한다.
'r'을 누르면 "refreshing in background..." 후 백그라운드로 완료되며, 지도는 완료 시점에 갱신된다.

| 입력 | 동작 |
|---|---|
| 마우스 클릭 · 화살표 | 셀 인스펙션(하단 2줄) — 단일 클릭은 오버레이를 열지 않는다(**더블클릭 = space/enter와 동일한 한 단계 드릴다운**) — 페이지 범위·유형·객체명(**종류 배지 접두** ` H `schema.table / ` I `schema.table 인덱스명 / ` ∞ ` OOS / ` ǒ ` OVF (배지 배경=범례 종류색: 힙=파랑·인덱스=초록·오버플로=주황, `[g]`는 테두리와 OOS ` O `·OVF ` v ` ASCII 전환)), 오프라인 해석)·VFID·파일 페이지 통계. temp 파일은 생성 시각 표시. **슬롯 박스에서는 선택 슬롯의 레코드 OID(`vol|page|slot`)·유형·길이·오프셋(또는 OVF 청크 `chunk i/N`)**을 표시하며, `PAGE_HEAP` 슬롯 0 은 `heap header (HEAP_HDR_STATS)`/`heap chain (HEAP_CHAIN)`, bestspace map 슬롯 1 은 `bestspace map (HEAP_BSMAP)` 로 라벨링하고 `[OOS]` 태그는 `storage_format >= 1` 볼륨의 사용자 레코드(슬롯 1 이상)에만 붙인다. 볼륨 헤더 페이지(p0)에서는 **헤더 필드 디코드**(iopg/purpose/nsect/stab/chkpt_lsa/생성시각 — spacedb·서버 없이 헤더 실물 확인) |
| Enter | Space와 완전 동일 — 지도에서도, 오버레이 어느 뎁스에서도 한 단계 깊이(디스패치 전 space로 정규화) |
| Backspace | 한 단계 위로 |
| `<` `>` | 볼륨 이동 (임시 볼륨 포함, 순환; -V 지정 시 선택 볼륨만) |
| Tab | **드릴다운 오버레이** 열기/닫기 — 지도 위에 겹치는 **4박스 스택**(위=섹터 그리드, 중간=페이지 바이트 분포, 아래=슬롯/OVF 체인). 닫으면 지도 복원 |
| Space | **한 단계 깊이**: 지도 → 오버레이(섹터 그리드) → 페이지 바이트 → 슬롯 → (한 번 더) 지도 복귀(순환). 각 단계에서 화살표로 선택을 움직이면 상태줄에 인스펙션(페이지=객체명·슬롯통계 / 바이트 셀=~오프셋·용도 / 슬롯=OID·유형·길이 / p0=볼륨 헤더 디코드). Bksp = 한 단계 위로 |
| `1` `2` `3` | 박스 포커스 직행 — 1=섹터 그리드(페이지 선택, 경계에서 이웃 섹터로 넘어감) / 2=페이지 바이트 셀 / 3=슬롯(또는 OVF 체인) |
| Enter / Bksp (포커스 중) | Enter = Space와 동일(전진) / Bksp = 후퇴. **슬롯(최심부)에서는 화살표=선택뿐이고 space/bksp 어느 쪽이든 지도 복귀** |
| `[` `]` | (드릴다운 오버레이가 열린 상태에서) 패널에 표시할 페이지를 커서 섹터의 할당 페이지 사이에서 순회 |
| `f` | **파일 뷰** — 볼륨의 파일 목록 오버레이(이름·섹터 수). 위/아래로 고르면 **그 파일/객체 소유 셀은 종류별 배경색(힙 남색·인덱스 진초록·오버플로 어두운 주황)으로 마킹, 나머지는 회색**(volume→file→sector 역방향 탐색). 열 때 선택 중인 것의 파일이 자동 선택되고(지도=커서 셀, **드릴다운 중=앵커 페이지의 파일**) 지도 커서 이동을 따라간다. 목록 행은 표준 종류 배지(` H ` / ` I ` / ` ∞ ` / ` ǒ ` 색 칩)로 구분. space/enter=첫 섹터로 커서 점프, f/esc=닫기. 하단바에 파일 상세(VFID·유형·섹터/페이지 통계) |
| `r` | 즉시 새로고침 (직전 정상·임시 볼륨 부재 상태에서 `_lgat` `append_lsa`/`chkpt_lsa`/`mvcc_next_id` 와 모든 볼륨 `(size, mtime)` 이 동일하면 파일별 `pread` 0회 전역 단락; 변경 시 섹터 테이블과 파일·트래커 페이지의 LSA 만 보고 바뀐 것만 다시 읽는 증분 방식. 초기 기동 시 `FILE_TRACKER` 읽기에 실패해 `trackerState == -1` 이었으면 함께 재시도하며, 일부 볼륨의 섹터 테이블 읽기 I/O 오류 시 실패한 볼륨의 직전 상태만 보존한 채 정상 볼륨은 커밋하고(같은 새로고침에서 무효화·재사용된 파일이 보존 볼륨에 가진 섹터는 소유자 미상(`?`)으로 표시하고, 헤더 볼륨이 스킵된 기존 파일의 정상 볼륨 섹터 중 다른 활성·신규 파일이 소유하지 않은 섹터만 저우선순위 폴백으로 표시하며 `unverified - header vol skipped` / `unverified_owner_sectors` 로 구분한다) 하단 상태줄과 `[!]` 진단에 에러 세부(`errno`)를 알린다. 백그라운드 작업으로 볼륨 목록 배리어가 타임아웃되면 볼륨 재스캔을 예약해 새로고침 완료 직후 자동 실행하고, 재스캔 뒤 `-V` 선택 볼륨이 0개가 되면 종료한다) |
| `a` | 자동 새로고침 토글(주기 `--tick=SEC`, 기본 2초) — 라이브 모니터(매 틱 `_vinf` + temp 재스캔 및 `--bufmap` 동기화·삭제 감지; 워커 A OOM 시 자동 중단·상태줄 오류) |
| `!` | **라이브 무결성 진단 뷰** — 현재 `DiagnosticsEngine` 소견·참고(notes)·서버/디스크/hold 상태·영구 볼륨 inode 교체·FD pin 한계 초과 및 최근 I/O 오류 내역을 스크롤 페이저(`HelpPager`)로 즉시 확인(상단 헤더에 소견 개수 `⚠ N [!]` 실시간 배지 연동) |
| `m` | 캐시 상주 배경색 토글 — **전 뎁스 적용**: 지도 + 오버레이 섹터·페이지 배경(≥80% 밝은 회색/≥30% 어두운 회색), 페이지 박스는 제목에 `res n/4` 표기 |
| `c` | 커서 표시 전환 — 주황 강조(기본) ↔ 테두리 강조(`-m` 상주 음영이나 버퍼풀 배경이 가려지지 않게 유지) |
| `h` | 화면 해석 가이드 — 지도/패널/키 설명 + **[용어 5초 사전]**(페이지·섹터·슬롯·heap·idle·dead 등을 일상 비유로) |
| `l` | **한/영 UI 전환** — 범례·키 목록·상태줄·인스펙션 문구가 한글로 (배치 출력은 영문 고정) |
| `ESC` | 현재 열린 오버레이 닫기 (파일 뷰 `[f]` → 드릴다운 오버레이 → 논리 체인 `[p]` 순, 프로그램 종료는 안 함) |
| `q` | 종료 — 마지막 화면이 터미널에 그대로 남음 (모드만 복구) |
| 한글 자판 폴백 | IME 전환을 잊고 눌러도 동작 — 두벌식 자모 51자 및 완성형 한글 전체를 대응 영문 키로 역매핑 (`ㅂ`=q `ㄱ`=r `ㅁ`=a `ㅡ`=m `ㅗ`=h `ㅣ`=l `ㄹ`=f `ㅔ`=p `ㅎ`=g `ㅠ`=b `ㅊ`=c 등) |

첫 실행 시 하단 상태줄이 `new here? h = guide | l = 한글`로 시작해 도움말과 한글 전환의 입구를 알려준다.
슬롯 인스펙션의 `free`/`len`/`off`는 바이트 단위(`B`)를 병기한다.

드릴다운 오버레이는 **지도 위에 겹치는 세로 4박스 스택**(기본 폭 36·내용 32칸, 넓은 터미널에서는 폭 68·내용 64칸으로 자동 확장)이다 — 탭 전환 없이
[sector 그리드 32×2(--deep 시 제목에 `sector N  del X vac Y` 병기)] → [page 바이트 분포(슬롯 페이지는 `hdr/rec(또는 oos)/free/dir/frag` + `del/vac` 푸터, OVF 비슬롯 페이지는 `hdr/ovf/free` + `used X/YB` 푸터)] → [slots(또는 OVF 청크 체인)] → [slots 박스 하단에 슬롯 문자 범례] → **[info 박스]**(뎁스별 선택의 **간결한 정체 정보** live — F1 객체부/F2 클래스+~bytes/F3 OID+객체명) 네 박스가 **동시에** 보인다. **하단 상태바는 모든 뎁스에서 풀 상세 인스펙션**(크럼·객체명·슬롯/파일 통계·OID 유형/길이/오프셋)을 커서 이동마다 갱신한다, 위 박스의 선택이 아래
박스들을 실시간 갱신한다. 포커스된 박스는 제목이 굵은 시안으로 표시된다. 섹터 그리드에서 좌우 끝을
넘으면 같은 지도 셀의 이웃 섹터로 넘어가므로 멀티섹터 셀도 전부 순회된다. 바이트 셀은 실제 바이트 오프셋 순서(`64B/cell`)로 배치되며 한 셀 안에 여러 클래스가 겹치면 다수결 대표 클래스를 표시하므로 `~bytes` 경계가 셀 단위 근사치로 표시된다. 메인 지도의 파일 색·경계 톤 교대가 드릴다운 전 뎁스에 동일하게 흐르며, 상주 음영과 스크롤 창(`+` 마커) 동작도 일관되게 적용된다.
테두리 박스 문자는 프레임 전용(데이터 글리프는 확정폭 유지).

슬롯 뷰 문자: `H`=HOME `O`=OOS 청크 `N`=NEWHOME `R`=RELOCATION `B`=BIGONE `D`=MARKDELETED
`d`=DELETED_WILL_REUSE `A`=ASSIGN_ADDRESS `-`=해제 슬롯 `?`=미상/손상 후보 · OVF 비슬롯 체인: `V`=첫 청크(head) `v`=후속 청크(cont).

## 3. --check 소견 리포트

소견은 **참고 자료**다. 이상해 보이는 구조의 위치를 알려 줄 뿐 손상 여부를 판정하지 않으며, 실행 중 DB 의 시차나
찢어진 페이지 읽기로도 생길 수 있다. 판정은 `checkdb` 등 엔진 도구로 한다.

```
FINDINGS
  [vol 0] reserved sectors with no owning file: 2 (first sectid 2185) - tracker/page mismatch?
  [vol 32765] allocated pages exceed reserved pages - live-volume snapshot skew (rerun/refresh)
```

| 소견 | 의미 |
|---|---|
| volume_header_damaged | 열려는 볼륨(`vinf`·헤더 체인·임시 볼륨 등)의 헤더가 볼륨 헤더가 아님(bad magic, 자기검증 실패, 한 페이지보다 짧음, `nsect_total` 파일 크기 초과, 섹터 테이블 읽기 실패, `vinf`/체인 volid 불일치 또는 중복 volid) — 로그가 10.1 이상 릴리스를 가리킬 때. 그 볼륨은 지도에 없다 |
| volume_header_unrecognized | magic 은 CUBRID 볼륨인데 자기검증 실패, 로그에서 릴리스를 못 읽음 — 10.1 미만 구포맷인지 손상인지 가릴 수 없다. 그 볼륨은 지도에 없다 |
| unknown_owner_sectors | 예약·사용 중인데 소유 파일 미발견(볼륨 메타 영역 제외 — 지도·요약·JSON 모두 동일 정의) — 트래커/페이지 불일치 의심(`>256` 미상 섹터로 pass-1 스윕을 생략한 경우에는 이 소견 대신 아래 `sweep_skipped` note 로 보고하며 종료코드 2 를 내지 않음) |
| alloc_exceeds_reserved | 라이브 볼륨 스냅샷 시차 — 재실행/새로고침 권고 |
| stale_file_entry | 헤더는 있으나 섹터 대응 실패 — 스캔 중 drop/재사용된 파일 |
| duplicate_sector_owner | 서로 다른 파일의 `FTAB` 이 같은 섹터를 소유한다고 주장 — 먼저 등록된 소유권을 유지하고 중복 주장은 스킵해 카운트·최초 충돌 위치(`vol|sect`)를 보고 |
| corrupt_slotted_page | `--deep` 정밀 스캔 중 슬롯 페이지(`PAGE_HEAP`/`PAGE_BTREE`/`PAGE_CATALOG`/`PAGE_OOS` 등)의 `SPAGE_HEADER` 자기검증 실패 페이지 검출 |
| file_limit_exceeded | 발견 파일 수가 `kMaxFiles`(65,536)에 도달해 초과분 미집계 — 보고가 불완전할 수 있음 |
| idle_over_threshold | `--warn-idle=PCT` 지정 시: 영구 볼륨의 idle 공간이 임계(1..100%) 이상 — 회수 후보(temp 볼륨 제외). `--check` 없이 주면 이 소견만 종료코드 2 를 유발하고, `--check` 와 함께 주면 모든 소견이 종료코드 2 를 유발한다 |
| fragmentation | 예약 섹터 1,000개 이상인 영구 볼륨에서 소유자 교대(owner switches)가 예약 섹터의 2% 를 넘음(임시 목적 볼륨 제외) — 파일이 섞여 있다. 매체(회전/비회전) 병기 |
| fragmented_object | 위 영구 볼륨에서 가장 끼어 있는 객체 2개: 섹터 수·익스텐트 수·끼어든 상대 객체·경계 수 |
| bufmap_snapshot_mismatch | `--bufmap` 스냅샷의 버퍼 페이지가 64장 이상이고 그중 90% 를 넘는 수가 이 영구 볼륨에 미할당 — 오래됐거나 다른 DB 의 스냅샷(임시 목적 볼륨과 `sweep_skipped` 로 미프로브된 미상 섹터가 남은 볼륨은 제외). 그 미만의 미할당분은 정상(해제 페이지가 BCB 에 남음)이라 볼륨 헤더 `freed N` 으로만 표기 |

소견과 별도로 **note** 가 있다(텍스트 `note:` 줄, JSON `notes[]`). `tde_encrypted_pages`·`sweep_skipped` 는 DB 속성 안내라 종료 코드에 들어가지 않으며, `unsupported_volume_version` 은 범위 밖 버전으로 열었을 때 불완전/근접 스펙 표시로 종료 코드 `3` 을 낸다.

| note | 뜻 |
|---|---|
| tde_encrypted_pages | TDE 암호 페이지 존재(표본 수) — 키 없이 내용 해석 불가 |
| sweep_skipped | 소유자 미상 섹터가 256개를 넘어 pass-1 스윕을 생략함 — `--full-sweep` 재실행 안내 (종료 코드 비반영) |
| unsupported_volume_version | `-V` 로 선택된 볼륨 중 지원 범위 밖 버전을 근접 스펙으로 연 경우(`detected_version`·`applied_spec`·`message` 기록, 종료코드 `3`) |

열지 못한 볼륨은 소견과 별도로 지도 아래 `SKIPPED VOLUMES` 에 이유와 함께 나열한다(`--check` 와 무관; vinf 없이 열 때 발생한 체인 끊김 `chain broken` 과 볼륨 0 누락 `single volume` 도 같은 목록에 기록한다).
헤더 손상은 소견(`volume_header_damaged`, `--check` 지정 시 종료코드 2 · 미지정 시 `skipped_volumes` 로 종료코드 3)이고, 파일을 열 수 없는 경우(권한, 파일 없음, 체인 끊김)는 보고가
불완전하다는 뜻으로 종료코드 3 을 낸다(`-V` 로 열린 볼륨만 선택하면 제외). 둘이 겹치면 2 가 나오므로 종료 코드만으로는 불완전한지 알 수 없다 —
자동화에서는 JSON 의 `skipped_volumes` 가 비어 있는지로 보고가 완전한지 판단한다.

**지원 범위 밖 버전 (10.0 이하·11.5 초과·중간 미등록 버전)**: 볼륨이나 `_lgat` 에서 버전을 판별할 수 있으면 거부하지 않고 지원 목록(`src/storage/VolumeLayout.cpp` 의 `kSupportedVersions[]`)에서 가장 가까운 스펙으로 열어 보여 준다:
- 최소 지원 버전보다 낮으면(`9.x`·`10.0` 등): 가장 낮은 스펙(`10.1`) 적용 (16B 헤더 9.x 단독 파일도 오프셋 16 매직으로 자동 식별; 헤더 레이아웃이 다르므로 `purpose`·`stab`·`sys_lastpage` 를 신뢰하지 않고 `purpose: "unknown"`·`stab_trusted: false` 로 표시)
- 최대 지원 버전보다 높으면(`12.0` 등): 가장 높은 스펙(`11.5`) 적용
- 사이 버전인데 목록에 없으면: 그보다 작거나 같은 스펙 중 가장 높은 스펙 적용
- 어느 경우든 stderr·배치 머리(`warning:`)·`-i` 고정 상단 헤더·드릴다운 info 박스·JSON `notes[]` (`unsupported_volume_version`)에 `unsupported volume version <판별버전> - shown using <스펙> layout, values may be wrong` 문구를 항상 표시한다(`CORRUPT` 손상 표기와 구분, `findings[]` 비포함, 선택된 볼륨에 해당할 때 종료코드 `3`). 헤더의 섹터/테이블 값이 파일 크기를 벗어나면 해당 값을 쓰지 않고 지도·미리보기는 `?` 로, 배치·TUI 요약의 예약·유휴·미상 통계는 `unknown` / `unknown n/a`(JSON 은 `"stab_trusted": false` 와 함께 `sectors_reserved`/`unknown_sectors`/`idle_pages`/`idle_pct`/`fragmentation_pct` 를 `null`)으로 표시하며 계속 동작한다. 버전을 전혀 알 수 없는 경우만 `unknown`/`unrecognized` 로 둔다.

## 4. --format json (스키마 버전 1)

```bash
cub_volmap --format=json cbench | python3 -m json.tool
```

JSON 최상위에는 정수 필드 `"schema_version": 1` 이 포함된다.
- **하위 호환 추가**(새 선택 필드 추가)는 같은 메이저 버전(`1`)을 유지한다.
- **비호환 변경**(필드 개명·삭제·타입 변경·`findings[]`/`notes[]` 이동) 시 `schema_version` 을 증가시킨다.

### 최상위 필드 표 (`schema_version = 1`)

| 필드 | 타입 | 설명 |
|---|---|---|
| `schema_version` | int | JSON 출력 스키마 버전 (`1`) |
| `tool` | string | `"volmap"` |
| `db` | string | DB 이름 (`_vinf` 제거) |
| `timestamp` | string | 스냅샷 생성 시각 (`YYYY-MM-DD HH:MM:SS`) |
| `release` | string | 활성 로그 헤더에서 읽은 CUBRID 릴리스 문자열 (없으면 `""`) |
| `shutdown_state` | string | `"clean"` / `"not_clean"` / `"unknown"` |
| `discovery` | object | `{tracker: "read"\|"off"\|"unreadable", tracker_files, probed_sectors, reason}` |
| `server` | object | `{state, state_detail, pid, registered, up_sec, log_lock_pid}` (`state` 는 아래 고정 열거값 5종, `state_detail` 은 부가 설명 문자열 또는 `null`) |
| `maintenance` | object\|null | 실행 중인 유틸리티 `{utility, pid, elapsed_sec}` 또는 `null` |
| `disk` | object\|null | `{device, busy_pct, mb_s, server_mb_s}` (블록 장치 미확인·`/proc/<pid>/io` 가독 시 `device`/`busy_pct`/`mb_s` 는 `null`, `server_mb_s` 만 수치) 또는 `null` |
| `chain_notes` | array | vinf 없이 볼륨 파일 직접 열기 시 헤더 체인 안내(`basename fallback`·`chain broken`·`single volume`) 문자열 배열 (`chain broken`·`single volume` 은 `skipped_volumes` 에도 함께 기록) |
| `bufmap` | object (선택) | `--bufmap` 시 `{snapshot_epoch, num_buffers, resident, unflushed_pages, log_append_lsa, log_flushed_lsa, log_eof_lsa, oldest_dirty_lsa}` (`unflushed_pages` 는 `DIRTY \| FLUSHING` 합산) |
| `volumes` | array | 볼륨별 통계 (`volid`, `path`, `purpose`=`permanent`\|`temporary`\|`unknown`, `iopagesize`, `storage_format`, `stab_trusted`, `sectors_total`, `sectors_reserved`, `pages_allocated`, `owner_switches`, `unknown_sectors`, `unverified_owner_sectors`, `tde_pages_probed`, `idle_pages`, `idle_pct`, `fragmentation_pct`, `media_rotational`, `buffered_pages`, `unflushed_pages`, `flushing_pages`, `buffered_freed_pages`; `stab_trusted` 가 `false` 면 `sectors_reserved`·`unknown_sectors`·`idle_pages`·`idle_pct`·`fragmentation_pct` 는 `null`, `unverified_owner_sectors` 는 헤더 볼륨이 스킵된 기존 파일에서 저우선순위 폴백으로만 소유가 추정된 섹터 수(정상 실행 시 `0`), `<= 10.0` 등 헤더 호환 불가 시 `purpose`=`"unknown"`) |
| `files` | array | 파일별 통계 (`vfid`, `type`, `class`, `index`, `pages_total`, `pages_user`, `pages_free`, `pages_ftab`, `sectors`, `alloc_pages`, `tracked`: `true`\|`"deleted"`\|`false`\|`null`) |
| `by_kind` | object | 파일 종류별 집계 (`data`, `index`, `catalog`, `system`, `temp`) |
| `compaction_priority` | array | 영구 볼륨 대상 단편화·정비 우선순위 후보 목록 (임시 볼륨 제외) |
| `skipped_volumes` | array | 열지 못한 볼륨 목록 (`listed_volid`, `path`, `damaged`, `cause`, `reason`; vinf 없는 체인 끊김·볼륨 0 누락 포함) |
| `findings` | array | 진단 소견 객체 배열 (`finding` 키로 구분) |
| `notes` | array | 정보성·범위 참고 항목 배열 (`note` 키로 구분, 예: `tde_encrypted_pages`, `sweep_skipped`, `unsupported_volume_version` — `unsupported_volume_version` 만 종료코드 `3`) |

### `server.state` 열거값 (`schema_version = 1`)

| `server.state` | 나오는 조건 | `server.state_detail` |
|---|---|---|
| `"running"` | `cub_server` PID 를 확인했고 `/proc/net/unix` 에서 `cub_master` 등록 소켓(`cubrid_tcp_setup_server<pid>`)이 보임 (11.1+) | `null` |
| `"running_unverified"` | `cub_server` PID 를 확인했으나 릴리스가 11.1 미만이거나 `/proc/net/unix` 를 읽을 수 없어 등록 여부를 검증할 수 없음 | `"registration with cub_master is unverified (<11.1 or /proc/net/unix unreadable)"` |
| `"not_registered"` | `cub_server` PID 를 확인했으나(11.1+) `/proc/net/unix` 에 등록 소켓이 없음 (기동·복구 중이거나 마스터 미실행) | `"not registered with cub_master (recovering, or master not running)"` |
| `"not_running"` | 해당 DB 의 `cub_server` 프로세스가 없음 (`_lgat` 미잠금·`/proc/<pid>/fd` 미일치 포함) | 정상 종료 시 `null`, 비정상 종료(`is_shutdown == 0`) 시 `"not shut down cleanly: restart recovery has not run (or runs elsewhere)"` |
| `"unknown"` | `/proc` 을 읽을 수 없거나, 비-root 환경에서 `hidepid=1`/`2`·권한 제한으로 후보를 확인할 수 없거나, 미잠금 `_lgat` 에 대해 `/proc/<pid>/fd` 권한이 거부됨 | `"/proc not readable"` 또는 `"/proc hidepid or permission restricted"` |

- **stdout 은 JSON 문서만 담는다.** 볼륨 열기 실패·레이아웃 판별 경고·`-B` 로드 실패·`--deep` 스킵 안내 같은 진단 메시지는 stderr 로만 나간다
  (`-o` 파일도 같다). 라이브 서버에서 spill 볼륨이 스캔 도중 사라져도 문서는 깨지지 않는다.
- **`-V` 는 `volumes[]`, `compaction_priority[]`, `skipped_volumes[]`, 볼륨별·파일별 `findings[]`, `unsupported_volume_version` (`notes[]`/경고/종료코드 3) 를 함께 거른다**(`files[]`, `by_kind`, 그리고 DB 전체 범위 밖 여부에 따른 전역 탐색 소견 `duplicate_sector_owner`·`file_limit_exceeded`·`stale_file_entry` 건너뜀 여부는 DB 전체 기준). 지정한 volid 가 DB 에 존재하지 않으면 오류를 출력하고 종료코드 1 로 종료한다.
- 클래스·인덱스 이름 등은 JSON 문자열로 이스케이프된다(따옴표·백슬래시·제어문자·`0x7F` 및 비유효 UTF-8 바이트는 `\u00XX` 로 변환, 유효 UTF-8 은 유지). 텍스트 리포트는 원래 이름 그대로다.

## 5. 활용 예

```bash
cub_volmap cbench                       # 전체 지도
cub_volmap -m cbench                    # 어느 영역이 메모리에 올라와 있나
cub_volmap -i cbench                    # a+m 켜고 loaddb/백업/스필이 볼륨·캐시를 채우는 모습 관찰
cub_volmap -i --deep cbench             # 패널에서 섹터 단위 del/dead 집계까지
cub_volmap --deep -V 0 cbench           # vol0 레코드 밀도·포워딩 비율 (재배치 대상 선정)
cub_volmap --check cbench               # 무결성 소견 (모든 소견 → 종료코드 2)
cub_volmap --warn-idle=30 cbench        # 영구 볼륨 idle 30%↑ 만 종료코드 2 (cron 용량 경보)
cub_volmap --format=json cbench > m.json
cub_volmap -f -o map.txt cbench         # 페이지 단위 전량 덤프
cub_top -b --bcb-dump cbench.bcb cbench &               # (터미널 1) 버퍼풀 스냅샷을 매 프레임 갱신
cub_volmap -i -m -B cbench.bcb cbench                   # (터미널 2) 페이지캐시(-m)+버퍼풀(-B) 층을 한 지도에
cub_volmap --plain --check -B cbench.bcb cbench         # 볼륨별 buf/unflushed/freed + 스냅샷 정합 소견
cub_volmap /path/to/olddb_vinf                          # 서버 없는 장비에서 10.x 백업 볼륨 분석
```

## 6. 화면이 깨질 때 (Troubleshooting)

지도 글리프는 전부 반각 확정폭 문자(6점 점자 U+2800대 + 블록 요소 + ASCII)만 사용하지만,
터미널 폰트에 점자 글리프가 없거나 폰트 폴백이 전각으로 그리면 격자가 어긋나 보일 수 있다.

1. 폰트를 점자 블록을 포함한 고정폭 폰트(D2Coding, Noto Sans Mono, JetBrains Mono 등)로 변경
2. 원격 터미널(PuTTY 등)은 문자셋을 UTF-8로 설정
3. 그래도 깨지면 `--plain` — ASCII 전용 출력으로 어떤 터미널에서도 안전 (인터랙티브 테두리·배지가 깨질 때는 `g` 키로 ASCII 전환)

## 7. 빌드 · 지원 버전 · 헤더 유지관리

- **기본 오프라인 빌드**: `sh tools/build_standalone.sh` — `third_party/cubrid_headers/` 에 포함된 헤더로 네트워크·CUBRID 소스 없이 빌드한다.
- **외부 소스 빌드**: `SRC=/path/to/cubrid-src sh tools/build_standalone.sh` (`BUILD` 미지정 시 `$SRC/build_release` 사용, `config.h` 가 없으면 stderr 안내 후 내장 `gen/`·`stub/` 폴백). 내장 기준 커밋과 호환되는 CUBRID 11.5 (`develop`) 소스 전용이며 `11.4` 이하 소스에서는 컴파일되지 않는다.
- **버전·출처 확인 (`--version`)**: 기본 빌드는 `cub_volmap 0.7 (headers: <해시12자>, CUBRID <버전>, vendored; supported volumes: <최소>-<최대>)`, 외부 소스는 `external SRC` 로 표시한다. 지원 범위는 `src/storage/VolumeLayout.cpp` 의 단일 목록(`kSupportedVersions[]`)에서 산출하며, 내장 기준 헤더는 `CUBRID/cubrid` `develop` 의 특정 커밋(`third_party/cubrid_headers/HEADER_SOURCE.txt`)에 고정돼 있다.
- **회귀 검사 스크립트 (`tools/`)**:
  - `tools/check-output-guard.sh` — `-o` 의 DB 파일·링크·블록 장치 덮어쓰기 거부 검증
  - `tools/check-heap-slots.sh` — `PAGE_HEAP` 슬롯 0·bestspace map dead 제외, 라벨, `[OOS]` 조건 검증
  - `tools/check-version-detect.sh` — `_lgat` 릴리스 검증, 미검증 폴백 차단, v10.0 `BelowMin` 처리 검증
  - `tools/check-proc-monitor.sh` — 유틸리티별 값 옵션 파싱 및 `_lgat` `F_GETLK` 서버 PID 매칭 검증
  - `tools/check-diskio.sh` — `/proc/diskstats` 오류 시 지표 초기화, 일시 오류 복구, PID 변경 초기화, overlayfs `/proc/<pid>/io` 독립 수집 검증
  - `tools/check-build-warnings.sh` — 개발(`g++`)·릴리스(`clang++`) 빌드 양쪽 경고 0건 검증
  - `tools/tests/` — 리뷰 수정의 합성 볼륨 재현 테스트(`check-repros.sh`, ASan/UBSan/TSan), 바이너리 새니타이저 실행, 체인 끊김·트래커·옵션·bufmap 검사. 각 스크립트의 요구 사항은 `tools/tests/README.md`

### 바이너리 받기 (GitHub Releases)

릴리스마다 바이너리는 하나다. `clang` + LLVM 런타임(`libc++`, `libc++abi`, `libunwind`, `compiler-rt`) + `musl` 로 정적 링크한 파일(GNU 런타임 오브젝트 0건)이라 설치할 라이브러리가 없고, 커널 버전 하한(`NT_GNU_ABI_TAG`)도 없다(실제 RHEL/CentOS 6 · 커널 2.6.32 실행은 **미검증**). 어느 OS 에서 받든 상관없고, 받은 파일을 필요한 장비로 복사하면 된다.

```sh
# 최신 릴리스: 가장 새 cub_volmap-v* 태그를 찾아 바이너리만 받는다
TAG=$(curl -fsSL https://api.github.com/repos/CUBRID/cubrid-contrib/releases | grep -o '"tag_name": *"cub_volmap-v[^"]*"' | head -1 | cut -d'"' -f4)
curl -LO https://github.com/CUBRID/cubrid-contrib/releases/download/$TAG/cub_volmap
chmod +x cub_volmap && ./cub_volmap --version

# 선택: 체크섬 확인 (.sha256 이 각 산출물 옆에 있다)
curl -LO https://github.com/CUBRID/cubrid-contrib/releases/download/$TAG/cub_volmap.sha256
sha256sum -c cub_volmap.sha256

# 바이너리 + LICENSE·NOTICE·문서
V=${TAG#cub_volmap-v}
curl -LO https://github.com/CUBRID/cubrid-contrib/releases/download/$TAG/cub_volmap-$V-linux-x86_64.tar.gz
tar xzf cub_volmap-$V-linux-x86_64.tar.gz && cub_volmap-$V/cub_volmap --version
```

특정 버전은 조회 대신 `TAG=cub_volmap-v<X.Y>` 를 직접 넣는다. `wget` 도 같고, 브라우저로 [릴리스 페이지](https://github.com/CUBRID/cubrid-contrib/releases)에서 받아도 된다. CentOS 6 의 오래된 `curl` 이 GitHub(TLS 1.2 필수)에 접속하지 못하면 다른 장비에서 받아 `scp` 로 옮긴다.

### 릴리스 만들기 (유지보수자)

| 항목 | 규칙 |
|---|---|
| 태그 | `cub_volmap-v<X.Y[.Z]>` (예 `cub_volmap-v0.7`). 태그의 버전이 `VOLMAP_VERSION` 으로 빌드에 전달되어 `--version` 에 표시된다 |
| 산출물 | `cub_volmap` (바이너리 단독) 과 `cub_volmap-<X.Y>-linux-x86_64.tar.gz` (바이너리, LICENSE, NOTICE, `LICENSES/musl-COPYRIGHT`, `LICENSES/llvm-LICENSE.TXT`, README.md, docs/usage.md, HEADER_SOURCE.txt), 각각 `.sha256` 동반 |
| 릴리스 노트 | `RELEASE_NOTES-<X.Y>.md` 자동 생성(설치 명령·내장 헤더 커밋·지원 범위·체크섬). **Changes** 절은 게시 전에 직접 적는다 |
| 바이너리 요건 | `tools/build_release.sh` 의 `clang + libc++/libc++abi/libunwind/compiler-rt + musl` 정적 링크. 링크 맵 GNU 런타임 0건, `.comment` GCC 흔적 0건, `PT_INTERP` 없음, `NT_GNU_ABI_TAG` 없음(커널 하한 없음), x86-64 기본 ISA. 하나라도 어긋나면 빌드가 실패한다 |

```sh
sh tools/release.sh 0.7              # clang+LLVM+musl 정적 빌드 → --version/--help/정적·ABI·GNU 0건 확인 → dist/ 에 바이너리·tar.gz·.sha256·노트
git tag -a cub_volmap-v0.7 -m "cub_volmap 0.7" && git push origin cub_volmap-v0.7
sh tools/release.sh 0.7 --publish    # gh 인증 상태에서 초안(draft) 릴리스 생성. 워크플로가 대신 만들어도 된다
```

`tools/build_release.sh` 는 공식 `musl 1.2.6` 및 `LLVM 22.1.8` 소스를 `${XDG_CACHE_HOME:-$HOME/.cache}/cub_volmap-toolchain` 에 내려받아 스크립트에 고정된 SHA-256 으로 검증하고, `clang`/`clang++` 으로 직접 빌드해 캐시한다(호스트 `/usr/local/musl`·glibc 미사용). `sh tools/release.sh 0.7 --glibc` 는 호스트 `g++` 의 glibc 정적 빌드를 쓰는 개발용 경로다(커널 3.2 이상 필요, 릴리스에는 쓰지 않는다).

`tools/ci/cub_volmap-release.yml` 은 모노레포 루트 `.github/workflows/` 에 복사해 쓰는 GitHub Actions 워크플로다. 도구 디렉터리를 건드리는 PR 은 고정된 `clang-22` 릴리스 빌드·`tools/check-build-warnings.sh`·`centos:6` 컨테이너 실행·CLI 스모크 검사를 하고, `cub_volmap-v*` 태그 푸시는 같은 검사 뒤 초안 릴리스를 만들며, `workflow_dispatch` 는 지정 버전을 패키징만 한다.

### 지원 CUBRID 버전

| 버전 | 구분 | 비고 |
|---|---|---|
| `10.1 ~ 11.5 (develop)` | **지원** | `10.1` 무워터마크, `10.2–11.3` 은 `vol_creation` 이전 `-8B` 보정, `11.4` 이후 `vol_creation` 적용, `11.5` 는 `FILE_OOS`/`PAGE_OOS` 포함 |
| **범위 밖** (`<= 10.0`, `> 11.5`, 사이 미등록) | **근접 스펙 열람 (종료코드 3)** | 거부하지 않고 가장 가까운 스펙으로 표시(`warning:`·`-i` 고정 바·드릴다운·JSON `notes[]` 에 경고 명시, `findings[]` 제외). `<= 10.0` 등 헤더 호환 불가 시 `purpose: "unknown"`·`stab_trusted: false`(예약·유휴 통계 `unknown`/`null`)로 표시하고, 헤더 범위 초과 필드는 미사용·`?` 표시 |

### 엔진 헤더 갱신 및 새 버전 추가 방법

```sh
sh tools/update-headers.sh --check           # latest develop (또는 REF=<태그|해시> / SRC=<경로>) 와 차이 확인
sh tools/update-headers.sh --update --build  # 헤더·HEADER_SOURCE.txt 갱신 및 빌드 확인 (SRC 미커밋 수정 시 거부)
sh tools/smoke-test.sh [db|volume-file]      # 오프라인 빌드·--version·--help·--plain·JSON 검증
git add third_party/cubrid_headers && git commit
```

새 엔진 버전(11.5 이후 등)이 나오면 아래 순서로 반영한다:
1. `tools/update-headers.sh --update --build` 로 기준 헤더를 갱신하고 컴파일 확인.
2. 업스트림 엔진 소스(`disk_manager.c`·`file_manager.c/h`·`slotted_page.h`·`oos_file.hpp`)와 `src/ondisk/storage_ondisk_layout.hpp` 의 온디스크 구조체(`DISK_VOLUME_HEADER`·`FILE_HEADER`·`FILEIO_PAGE_RESERVED`·`SPAGE_HEADER`) 변경 확인.
3. 변경이 반영된 `src/storage/VolumeLayout.cpp` 의 `kSupportedVersions[]` 에 새 버전 스펙 추가(스펙 선택·경고 문구·`--version` 지원 범위가 함께 따라감). 필요 시 아래 소스 위치의 레이아웃 해석 로직 보완.
4. `README.md` 와 `docs/usage.md` 의 지원 버전 문구를 새 범위에 맞게 수정하고 `tools/smoke-test.sh` 통과 확인 후 커밋.

엔진 헤더나 온디스크 구조체가 바뀔 때 함께 점검할 소스 위치:
`src/ondisk/CubridHeaders.hpp`, `src/ondisk/storage_ondisk_layout.hpp`, `src/core/FormatUtil.cpp`, `src/storage/VolumeLayout.cpp`, `src/storage/Volume.cpp`, `src/storage/FileEntry.cpp`, `src/storage/FileDiscovery.cpp`, `src/storage/RecordInspector.cpp`.

## 8. 제한 사항 (Limitations)

| 항목 | 제한 내용 |
|---|---|
| 읽기 전용·라이브 시차 | 서버 연결·락 없이 읽으므로 실행 중 DB 에서는 더티 페이지 미반영 등으로 `alloc > reserved` 같은 스냅샷 시차가 생길 수 있다. 정식 무결성 판정은 `cubrid checkdb`, 정확한 용량 집계는 `spacedb` 를 사용한다. |
| TDE 암호화 볼륨 | TDE 암호 페이지는 감지만 하고(`E`, `tde_encrypted_pages` note) 키 없이 복호화하거나 내용을 해석하지 않는다. |
| temp 파일 소유자 | 임시 볼륨 파일의 소유 트랜잭션·세션은 디스크 헤더에 남지 않으므로 표시하지 않고 생성 시각을 대신 보여 준다. |
| OS·파일 권한 | `-m`·`--deep` 은 `mincore(2)` 를 사용하며 파일 소유자·쓰기 권한자·`root` 가 아니면 커널이 실상주 값을 주지 않아 `-m` 은 `resident unknown`, `--deep` 은 거부한다(종료코드 1). 비-`root` 환경에서 `/proc` 이 `hidepid=1`/`2` 등으로 제한되면 미관측 서버 상태를 `unknown` 으로 표시한다. |
| `--bufmap` (`-B`) 의존성 | `-B` 는 `cub_top --bcb-dump` 가 만든 스냅샷 파일(`CBCBMAP1` 포맷)을 필요로 하며 스냅샷 시각만큼 시차가 있다. `cub_top` 은 PR #7(미병합)에 제안된 도구이며, 없어도 `-B` 를 제외한 모든 기능은 독립 동작한다. |
| 추적·집계 상한 | 최대 추적 파일 수는 `65,536` 개이며 초과 시 `file_limit_exceeded` 소견을 낸다. `dead version` 통계는 `HOME`/`NEWHOME` 레코드만 집계한다(`PAGE_HEAP` 슬롯 0 및 bestspace map 페이지는 제외). |
| 플랫폼·소스 빌드 | Linux x86-64 리틀엔디안 전용이다. `build_standalone.sh` 의 `SRC=` 외부 소스 빌드는 11.5 (`develop`) 기준 커밋과 호환되는 소스만 지원한다(11.4 이하 소스 미지원). |
