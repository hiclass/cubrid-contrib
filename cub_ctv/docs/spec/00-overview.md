# cub_ctv 재구현 명세 개요 (Reimplementation Specification Overview)

이 명세 묶음(`docs/spec/`)은 소스 없이 문서만으로 `cub_ctv` 를 같은 동작·같은 출력·같은 기록 형식으로 다시 작성할 수 있도록 쓴 것이다. 각 문서는 소스(`src/`)에서 직접 옮겼고, 소스와 다르면 소스가 기준이다.

## 1. 도구의 정의

| 항목 | 내용 |
|---|---|
| 목적 | 실행 중인 CUBRID `cub_server` 의 크리티컬 섹션(CS) 경합을 대상 프로세스에 접속하지 않고 보여 준다: 누가 쥐고 누가 기다리는지, 얼마나 잃는지, 어느 세션인지 |
| 판독 방법 | `/proc/<pid>/maps`(라이브러리 위치), `/proc/<pid>/mem` pread, `process_vm_readv`(작은 범위 묶음), procfs 텍스트(task·stat·comm·fd·diskstats) |
| 하지 않는 것 | ptrace attach, 대상 메모리 쓰기, 대상 잠금 획득, SQL 접속, csql/CAS/tranlist 실행, 엔진 소스 변경 |
| 엔진 정보 출처 | CUBRID 헤더를 쓰지 않는다. 심볼은 대상이 매핑한 `libcubrid.so` 의 ELF 에서 찾고, 구조체 오프셋은 런타임 불변식(I-0~I-20)으로 찾거나 그것에서 유도해 교차검증한다 |
| 검증 실패 시 | 필수 구조(CS 배열)는 불변식 id 와 함께 거부(종료 1), 부가 정보(트랜잭션·스레드·풀)는 그 기능만 강등하고 레이아웃 줄에 표시 |
| 산출물 | 단일 실행 파일 `cub_ctv`(정적 링크 우선) |

## 2. 모듈 층과 문서 대응

의존은 대체로 위 층에서 아래 층으로 흐른다. 예외: `die` 의 화면 복원(`screen_restore`), 덤프 경로의 JSON·색 출력(`json_fstr`·`json_ident`·`clr`)과 프레임 풀 필드 기록, 프레임의 판정 이력·시계 사용(`history_export`·`mono_s`). 필드 검증 상태·재시도 일정·강등 비트·tty 상태·기록 파일 상태는 각각 한 모듈만 쓴다.

| 층 | 모듈 | 명세 문서 |
|---|---|---|
| 기반 | `ctv_text.c` `ctv_mem.c` `ctv_field.c` `ctv_sched.c` `ctv_msg.c` `ctv_os.c` `ctv_proc.c` `ctv_elf.c`, `build.sh`, `ctv.h` 공통부 | [01-base.md](01-base.md) |
| 대상 해석 | `ctv_cs.c` `ctv_pool.c` (+ `ctv_dump.c`) | [02-cs-pool-dump.md](02-cs-pool-dump.md) |
| 대상 해석 | `ctv_tran.c` | [03-transactions.md](03-transactions.md) |
| 대상 해석 | `ctv_thr_probe.c` `ctv_thr.c` | [04-threads.md](04-threads.md) |
| 프레임 | `ctv_frame.c` `ctv_rec.c` | [05-frame-record.md](05-frame-record.md) |
| 표시·실행 | `ctv_verdict.c` `ctv_screen.c` `ctv_rows.c` `ctv_json.c` `ctv_present.c` `ctv_term.c` `ctv_sampler.c` `ctv_live.c` `ctv_replay.c` `cub_ctv.c` | [06-display-run.md](06-display-run.md) |

엔진 쪽 배경(CS 가 무엇을 지키는지, 진입·대기 규칙, 통계의 뜻)은 `docs/critical-sections.md`, 불변식 원장은 `PR.md` 부록 A.

## 3. 데이터 흐름

```text
/proc/<pid>/maps ─► ELF(libcubrid.so) ─► 심볼: csectgl_Critical_sections, sync_Stats, log_Gl, cubthread::Manager
                                              │
/proc/<pid>/mem ─► ctv_mem ─► 프로브(불변식) ─► CS_LAYOUT / TRAN_GEOM / THR_GEOM (+ FIELD 6개, SCHED)
                                              │
              라이브: 샘플러(LIVE_WIN, --hz) ──┤── 스냅샷: CS 행 1회
                                              ▼
                       view_capture: VIEW_FRAME (화면 한 장의 모든 답, 한 시점)
                        │                │                       │
                        ▼                ▼                       ▼
                 표시(rows/screen/json)  --record (CTVREC 5)     --dump (JSON, 재생 불가)
                        ▲
--replay ─► ctv_rec: 기록 줄 → VIEW_FRAME 복원 (같은 표시 코드)
```

규칙: 표시 코드는 프레임에서만 답을 받는다. 그래서 같은 보기 옵션이면 라이브 화면과 그 기록의 재생 화면이 바이트 단위로 같다.

## 4. 실행 모드

| 모드 | 입력 | 동작 | 명세 |
|---|---|---|---|
| 도움말 | 인자 없음, `--ko`/`--en` 만, `-h` | 사용법 출력, 종료 0 | 06 |
| 목록 | `-l` | cub_server pid·DB 목록 | 01, 06 |
| 스냅샷 | `<db>` 또는 `<pid>` | CS 표 + 트랜잭션 표 + 풀 1회 | 02~06 |
| 표만 | `--trans` (기록·덤프 없음) | 트랜잭션 표만, 스레드 프로브 생략 | 03, 06 |
| 라이브 | `-i` | `--hz` 샘플링, `--interval` 마다 출력(터미널=요약 화면, 파이프=스크롤) | 06 |
| 기록 | `--record FILE`, 라이브 `[r]` | 프레임을 CTVREC 5 로 | 05 |
| 재생 | `--replay FILE` | 기록을 같은 표시 코드로(터미널=대화형) | 05, 06 |
| 덤프 | `--dump FILE` | 읽은 것 전부 JSON(재생 불가) | 02 |

## 5. 공통 규약

| 항목 | 규약 |
|---|---|
| 언어 | 모든 사용자 메시지는 `M("영문", "한글")` 쌍. 선택은 `LC_ALL` → `LC_MESSAGES` → `LANG` 의 앞 2글자가 대소문자 무시로 `ko` 이면 한글, `--ko`/`--en` 이 우선(명령줄 어디에 있든, 마지막 것). 메시지는 UTF-8 이므로 한글은 UTF-8 로캘에서만: 문자셋(`LC_ALL` → `LC_CTYPE` → `LANG` 의 코드셋)이 UTF-8 이 아니면 영문(경고 1줄). 영문 출력은 ASCII 만 쓴다. 표 헤더·상태 토큰은 정렬을 위해 항상 영문 |
| 시계 | 간격·주기·재시도 일정은 단조 시계(`mono_s()`, `CLOCK_MONOTONIC`)로 잰다: 벽시계가 바뀌어도(NTP step, `date -s`, VM 복원) 갱신이 멈추거나 몰리지 않는다. 벽시계(`time(NULL)`)는 화면·기록에 찍는 시각(`view.ts`, 녹화 파일명)에만 쓴다 |
| 외부 문자열 | 대상 메모리·procfs·경로·DB 이름에서 온 문자열은 출력 전 정화(`text_sanitize`: 제어 문자·깨진 UTF-8 을 `?`) |
| 폭 | 터미널 열 폭은 UTF-8 코드 포인트 단위(동아시아 전각·이모지 2열, 결합 문자·폭 없는 문자 0열, 그 밖 1열; `src/ctv_width.h`) |
| 오류 | `die()` 는 대체 화면을 먼저 복구하고 stderr 에 `cub_ctv: ` 접두로 출력, 종료 1 |
| 강등 | 강등 비트(`DEG_*`)는 `deg_set` 만 바꾼다. 레이아웃 줄과 덤프의 `degraded_features` 가 같은 이름표(`deg_names`)를 쓴다 |
| 파일 생성 | 기록·덤프 파일은 0600, 심볼릭 링크 거부, 정규 파일·링크 1개·소유자 확인 |
| 코드 형식 | C, GCC 기본 표준(`-std` 미지정 = gnu17), `_GNU_SOURCE`, GNU 들여쓰기(함수 이름 0열, 중괄호 별행), 주석은 현재 동작만 1~2줄 |

## 6. 재구현 수용 기준

재구현은 아래 시험을 모두 통과해야 같은 것으로 본다. 서버가 필요 없는 시험은 고정물(`tests/fixtures/`)만으로 돈다.

| 시험 | 확인하는 것 | 서버 |
|---|---|---|
| `tests/check_msg_pairs.py` | 한/영 메시지 쌍의 서식 지시자 동일 | 불필요 |
| `tests/t5_replay.sh` | 고정물 재생 6보기 == 골든 (바이트) + JSON 유효 + 비 UTF-8 로캘은 영문 | 불필요 |
| `tests/t6_view_roundtrip.sh` | 주입한 프레임 기록 → 재생 동일 | 불필요 |
| `tests/t8_replay_keys.py` | 재생 키·요약 화면 (pty) | 불필요 |
| `tests/t11_ident_delta.sh` | 신원 키프레임·변화분 재생, 구간 이동 | 불필요 |
| `tests/t12_field_sched.sh` | FIELD·SCHED 규칙 | 불필요 |
| `tests/t13_verdict.sh` | 판정 수치 골든 | 불필요 |
| `tests/t14_slot_reuse.sh` | 구간 중 재사용된 슬롯: 소유자·대기 홉·세션이 목격된 클라이언트(떠난 클라이언트) 표시 | 불필요 |
| `tests/t15_screen_fit.py` | 요약 화면이 터미널 크기에 맞음: 스크롤 없음, 80칸 이상은 폭 초과 줄 없음 | 불필요 |
| `tests/t16_act_samples.sh` | 활동 샘플 수 ≤ 구간 샘플 수(tran −1 대기자 여럿, 같은 tran 의 워커 여럿 포함), 그 기록 재생 | 불필요 |
| `tests/t17_target_pick.sh` | 대상 선택: DB 이름 우선, 같은 이름 여럿 거부, `--pid` | 불필요 |
| `tests/t18_demote_holder.sh` | 강등된 owner 의 보유 집계(HA 로그 플러시) | 불필요 |
| `tests/t19_readers_most.sh` | writer 전체의 보유가 점유의 절반 미만이면 보유자 미지목(reader 다수) | 불필요 |
| `tests/t20_utf8_ranges.sh` | UTF-8 둘째 바이트 범위(RFC 3629), 정화·JSON 유효 | 불필요 |
| `tests/t21_clock_use.sh` | 시계 사용 규약(00 '시계') 소스 검사 | 불필요 |
| `tests/t22_os_per_cs.sh` | OS 상태의 (스레드, CS) 귀속, 스레드당 판독 상한, 판정 디스크/CPU = 보유자 스레드, 최소 판독 수와 짧은 구간 표시, 손상된 `O` 줄·헤더 hz 거부 | 불필요 |
| `tests/t23_read_timing.sh` | 상태 판독이 보유의 어느 시점에든 같은 확률로 떨어지는가(블록당 무작위 1표본), 판독 수의 하한·상한, 보유가 끝난 뒤의 판독 제외 | 불필요 |
| `tests/t24_replay_inputs.sh` | 픽스처가 지나지 않는 판독 경로의 최소 기록(유휴 서버, 신원 변화분이 빈 프레임, 05 §10.2 예시 기록)의 재생 | 불필요 |
| `tests/t25_fuzz_replay.sh` | 손상된 기록의 재생: 고정 입력과 씨앗 고정 변형 기록에서 크래시·멈춤·목록에 없는 sanitizer 지적 없음 | 불필요 |
| `tests/t26_torn_time.sh` | 찢겨 읽힌 누적 시간의 재판독 | 불필요 |
| `tests/t27_engine_holder.py` | 이름·스레드를 모르는 엔진 보유자의 판정 문구 | 불필요 |
| `tests/t28_quit_restore.py` | Ctrl-\(SIGQUIT) 뒤 터미널 복원 | 불필요 |
| `tests/t29_exit_keeps_frame.py` | q·Ctrl-C·Ctrl-\ 뒤 마지막 프레임 유지, 속성 해제 | 불필요 |
| `tests/t30_thr_lookup.sh` | 구간 중 스레드 표가 바뀐 경우의 owner·OS 상태 항목 | 불필요 |
| `tests/t31_tran_table_moves.sh` | 옮겨지거나 커지거나 사라진 트랜잭션 표 | 불필요 |
| `tests/t32_trans_away.sh` | `--trans -i` 의 표 일시 부재와 서버 종료 구분 | 불필요 |
| `tests/t33_tz.sh` | 기록한 시스템의 시각·오프셋 표시 | 불필요 |
| `tests/t34_ident_in_place.sh` | 같은 슬롯·pid 에서 사용자만 바뀐 클라이언트(신원 캐시, J, 표시) | 불필요 |
| `tests/t35_text.sh` | 양방향 제어 정화, 열 폭 표, `buf_cat` 잘림 | 불필요 |
| `tests/t36_elf_align.sh` | ELF 표 오프셋 정렬 | 불필요 |
| `tests/t37_tstp_orphan.py` | Ctrl-Z 정지가 버려질 때·될 때의 터미널 | 불필요 |
| `tests/t38_chain_moved.sh` | 걷기 뒤 큐 머리 재확인 | 불필요 |
| `tests/t39_text_paths.sh` | 외부 문자열 정화 경로 전부 | 불필요 |
| `tests/t40_die_winch.py` | die() 복원, SIGWINCH | 불필요 |
| `tests/t41_thr_count_short.sh` | 짧게 센 엔트리 개수, `thr_slot_is` | 불필요 |
| `tests/t42_os_table_full.sh` | OS 상태 표가 찬 구간 | 불필요 |
| `tests/fuzz_full.sh` | 퍼저 전체 실행(회귀 밖: 푸시 전, 기록 판독부 변경 시) | 불필요 |
| `tests/sanitize.sh` | 서버가 필요 없는 시험 전부를 ASan + UBSan 빌드로 재실행 | 불필요 |
| `tests/t2_show_compare.py` | 엔진 `SHOW CRITICAL SECTIONS` 값이 전후 판독 사이 + 자기영향 0 | 필요 |
| `tests/t4_trans_check.sh` | 트랜잭션 표 == `cubrid tranlist` | 필요 |
| `tests/t7_record_equiv.sh` | 라이브 화면 == 그 기록의 재생 | 필요 |
| `tests/t9_quick_trace.sh` | 부하 중 판정·대기 세션 식별 | 필요 |
| `tests/t10_os_probe.sh` | OS tid·스레드 이름·대기 사유 | 필요 |

## 7. 읽는 순서

1. 이 개요 → 2. `01-base.md`(판독·텍스트·필드·일정 규칙) → 3. `02`~`04`(대상 구조와 불변식) → 4. `05`(프레임과 기록 형식) → 5. `06`(판정 계산, 출력 형식, 루프와 키).
