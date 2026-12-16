# 빌드 (Build)

```sh
./build.sh          # src/ 에서 musl-gcc -O2 -Wall -Wextra -Wshadow -I. -static <build.sh 의 소스 목록> -o ../cub_ctv
```

| 항목 | 내용 |
|---|---|
| 요구 | gcc, musl-gcc(권장) 또는 glibc-static. 외부 라이브러리 없음. 테스트: bash, python3. 서버 시험: CUBRID 설치본·csql |
| 기본 빌드 | musl-gcc 가 있으면 musl 로 완전 정적 링크(`built (full static, musl)`). 없으면 glibc 정적 링크로 빌드하고 `musl-gcc not found - building with glibc (runs on kernel 3.2 or later; docs/build.md)` 출력. 다른 이름의 musl-gcc 는 `MUSL_GCC=<경로> ./build.sh` |
| 실행 커널 | musl 빌드: 2.6.32(CentOS 6) 이상. glibc 정적 빌드: 3.2 이상(그보다 낮으면 `FATAL: kernel too old` 로 시작하지 않음). 커널에 `process_vm_readv`(3.2)가 없으면 묶음 판독을 범위마다 `/proc/<pid>/mem` pread 로 바꿔 읽는다(같은 값, 시스템 콜 수만 많아짐) |
| musl 설치 | Debian·Ubuntu: `apt install musl-tools`. Rocky·RHEL 9 은 저장소(EPEL 포함)에 없어 소스로 설치한다: https://musl.libc.org/releases/ 의 `musl-<버전>.tar.gz` 를 받아 `./configure --prefix=/usr/local/musl && make && make install` 뒤 `ln -s /usr/local/musl/bin/musl-gcc /usr/local/bin/`. 검증한 버전은 1.2.6 |
| glibc 빌드 | `./build.sh --glibc` — musl-gcc 가 있어도 glibc 로 정적 링크(정적 libc 가 없으면 동적 링크로 빌드하고 `full-static unavailable - building dynamic (libc only)` 출력) |
| 동적 빌드 | `./build.sh --dynamic` — glibc 를 동적 링크(재배포 시 LGPL 의무 회피, NOTICE 참고) |
| 산출물 | `./cub_ctv` musl 약 270KB(glibc 정적 약 1.2MB), `env -i ./cub_ctv` 실행 가능. 같은 기록의 재생 출력은 두 빌드가 같다 |
| 기타 인자 | `./build.sh --list-sources` — 소스 경로 목록(테스트용). 그 밖의 인자는 usage 출력 후 종료 코드 2 |
| 검증 빌드 | `CTV_CFLAGS=-DCTV_VERIFY ./build.sh` — 검증용 기록(트랜잭션 표 주소·개수 변화, 프로브 재시도의 판독 횟수·바이트·시간, CLIENTIDS 잠금 탐색 개수, 스레드 표 세대 변화와 그 뒤 owner→칸 결과, 칸의 tid 가 바뀌어 버린 판독)을 `VERIFY …` 줄로 stderr 에 낸다. 배포 빌드와 기록 파일 형식은 그대로다(`#ifdef CTV_VERIFY` 블록을 빈 줄로 바꾼 사본의 배포 빌드와 바이트 동일) |
| 커밋 | 바이너리는 `.gitignore` 로 제외 |


시험은 README.md §8(핵심 검증 시험, 사용자 간단 확인 시험).
