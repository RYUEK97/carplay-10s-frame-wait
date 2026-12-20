# CarPlay 10s Frame Wait

현대·기아 Gen5W(5W 내비) 헤드유닛에서 **무선 CarPlay 화면이 멈추는 증상**(음악은 계속 나오는데 화면만 멈춤)의 원인으로 지목된 **200ms 영상 프레임 대기시간**을 **10초**로 늘리는 NEMESIS 패키지입니다.

- 패키지 ID: `local.carplay.wait10s`
- 현재 버전: 1.0.3
- **실행 중인 CarPlay 프로세스의 메모리만** 바꿉니다. `/system`의 파일은 바꾸지 않습니다.
- 순정 바이트와 정확히 일치할 때만 쓰고, 그 밖의 경우에는 아무것도 하지 않습니다.

> 비공식 커뮤니티 패키지입니다. 사용에 따른 책임은 사용자에게 있습니다.

## 배경

순정 `libCarPlayCore.so`의 `AirPlayReceiverSessionScreen_ProcessFrames`는 영상 프레임을 읽을 때 대기시간으로 `-0x10000`(약 200ms)을 넘깁니다. 시간 안에 프레임이 오지 않으면 함수가 그대로 끝나 영상 스트림이 종료되고, 다시 시작하는 코드가 없습니다. 차량 Wi-Fi에서는 200ms 정도 끊기는 일이 흔해서, 간섭 한 번에 화면이 멈춘 채로 남는다는 분석입니다.

- 원인 분석: [Open-HMG/hmgapi-wireless-cp-aa #25](https://github.com/Open-HMG/hmgapi-wireless-cp-aa/issues/25)
- 같은 수정(메모리 레시피): [Open-HMG/hmgapi-wireless-cp-aa PR #26](https://github.com/Open-HMG/hmgapi-wireless-cp-aa/pull/26)
- 최초 수정: NEMESIS Enhanced Phone Projection ([xwtk/hmg_nemesis](https://github.com/xwtk/hmg_nemesis), [xwtk/projection.carplay-aa](https://github.com/xwtk/projection.carplay-aa))

**국내 차량에서 이 패키지가 필요한 이유**

국내 차량은 순정 NEMESIS로 Wi-Fi를 켜지 못해 `projection.carplay-aa`를 쓸 수 없습니다. 그래서 [StopDragon/korea-projection](https://github.com/StopDragon/korea-projection)으로 무선 CarPlay를 씁니다. 그런데 그 안의 HMG-API 무선 모드는 국내 V039 라이브러리(md5 `ef49c09b…`)를 "원래 Wi-Fi를 받는 빌드"로 보고 손대지 않습니다. 그 결과 국내 차량에는 200ms 대기시간이 그대로 남습니다.

## 바꾸는 내용

`ProcessFrames` 안의 명령 3개(10바이트)입니다. 가운데 명령은 대조용으로만 확인하고 바꾸지 않습니다.

| 바이트 | 명령 | 순정 | 수정 |
|---|---|---|---|
| 0–1 | `movs r7, #…` | `00 27` (#0) | `0a 27` (#10) |
| 2–5 | `add.w r4, r6, #0x38` | `06 f1 38 04` | 그대로 |
| 6–9 | `movt r7, #…` | `cf f6 ff 77` (#0xffff) | `c0 f2 00 07` (#0) |

r7 값이 `0xFFFF0000`(-0x10000, 약 200ms)에서 `10`(10초)으로 바뀝니다. 값의 의미(200ms / 10초)는 위 분석을 따릅니다.

## 동작 원리

1. **파일 확인 (서비스 시작 시):** `/system/lib/libCarPlayCore.so`를 읽기만 합니다. 순정 패턴이 정확히 한 번 있고 수정 패턴이 없을 때만 진행합니다.
   - 파일이 이미 10초면 `IDLE`, 패턴이 맞지 않으면 `REFUSE`를 남기고 대기합니다.
2. **프로세스 찾기:** `/proc/*/maps`에서 이 라이브러리를 실행 영역으로 올린 프로세스(보통 `com.daudio.app.dipo`)를 찾고 메모리 주소를 계산합니다.
   - 프로세스는 pid와 시작 시각을 짝으로 기억합니다. 그래서 DiPO가 재시작되면 새 프로세스로 보고 다시 처리합니다.
3. **메모리 확인:** 그 주소의 10바이트가 순정과 같을 때만 씁니다.
   - 이미 10초면 `ALREADY`, 다른 값이면 `REFUSE`를 남깁니다.
4. **쓰기:** 먼저 `/proc/<pid>/mem`으로 씁니다. 커널이 그 페이지를 해당 프로세스 전용 복사본으로 만든 뒤 쓰기 때문에(copy-on-write), 파일과 다른 프로세스는 영향을 받지 않습니다.
   - 이 방법이 막히면 ptrace로 4바이트씩 씁니다.
   - 바이트 0을 먼저 쓰고 6–9를 나중에 씁니다. 이 순서면 중간 상태 값이 순정과 비슷한 `0xFFFF000A`가 되고, 대기시간 0이 되는 일은 없습니다.
5. **검증:** 다시 읽어서 수정 값과 같으면 `PATCHED`를 남깁니다. 실패하면 3번까지 다시 시도한 뒤 `FAIL`과 원인을 남깁니다.
6. **조회 주기:** 결과가 나오기 전에는 1초마다 2번을 반복합니다.
   - 라이브러리를 올린 프로세스가 모두 최종 결과(`PATCHED`, `ALREADY`, `REFUSE`, `FAIL`)를 받으면, 전체 조회는 60초마다 합니다.
   - 그동안에도 처리한 프로세스가 살아 있는지는 1초마다 `/proc/<pid>/stat`으로 확인합니다. 종료되면 `GONE`을 남기고 바로 다시 찾습니다. 새 프로세스를 처리할 때까지(최대 60초) 1초 주기로 돌아가므로, DiPO가 재시작해도 약 1초 안에 적용됩니다.

## Korea Projection과 함께 쓰기

파일을 바꾸지 않으므로 HMG-API의 md5 확인은 그대로 통과합니다. HMG-API도 이 위치는 건드리지 않아서, 두 패키지는 겹치지 않습니다.

## 설치

1. [Releases](../../releases)에서 `CarPlay-10s-Frame-Wait-<버전>-USB.zip`을 받습니다.
2. 압축을 풀어 `NEMESIS.data`와 `packages` 폴더를 FAT32 USB 루트에 복사합니다.
3. 차에 연결하고 설치를 확인합니다.
4. **헤드유닛을 재시작**합니다. CarPlay가 연결되기 전에 적용되게 하기 위해서입니다.

## 확인

NEMESIS > My Packages > CarPlay 10s Frame Wait > **Launch**

- 토스트로 결과가 뜹니다: `적용됨: 실행 중 메모리 10초` / `아직 200ms` / `적용 안 함 (패턴 불일치)`
- USB가 꽂혀 있으면 `cp10s-logs/<날짜-시간>/`에 `status.txt`, `events.log`, `fix.log`가 저장됩니다.
- 기기 안 기록: `/data/nemesis/logs/local.carplay.wait10s/events.log`

| 기록 | 뜻 |
|---|---|
| `PATCHED` | 적용됨 (쓴 방법과 주소 포함) |
| `ALREADY` | 이미 10초 |
| `REFUSE` | 파일 또는 메모리 값이 예상과 달라 쓰지 않음 |
| `FAIL` | 쓰기 실패 (원인 포함) |
| `IDLE` | 파일 자체가 이미 10초 |
| `GONE` | 처리한 프로세스가 종료됨 (1초 주기로 새 프로세스를 찾음) |

## 되돌리기

패키지를 제거하고 재시작합니다. 메모리만 바꾸므로 재시작하면 순정으로 돌아갑니다. 단, 제거한 뒤 재시작하기 전까지는 이미 바꾼 프로세스가 10초를 유지합니다.

## 테스트 결과

| 차량 | 헤드유닛 | 라이브러리 | 결과 |
|---|---|---|---|
| 기아 K7 프리미어 (국내) | `wp_daudioplus_ygpe_kr`, 2026-09-02 빌드, Korea Projection 사용 | md5 `ef49c09b7ab5eb72298f9973443b66b3`, 파일 위치 `0x1483a` | 설치 직후와 재시작 후 모두 `PATCHED` (procmem), 파일 순정 유지 |

다른 차종에서 확인하셨다면 결과를 이슈로 남겨 주세요(`status.txt` 첨부).

## 부작용과 한계

- **진짜로 끊겼을 때:** Wi-Fi가 완전히 끊기면 화면이 바로 끝나는 대신 최대 10초까지 마지막 장면에서 기다릴 수 있습니다. NEMESIS와 HMG-API 수정본도 같습니다.
- **쓰기 차단:** 헤드유닛의 SELinux나 커널 설정에 따라 쓰기가 막힐 수 있습니다. 그 경우 `FAIL`만 남고 아무것도 바뀌지 않습니다.
- **펌웨어 업데이트:** 업데이트로 라이브러리가 바뀌면 패턴이 맞지 않아 `REFUSE`가 되고, 아무것도 쓰지 않습니다.
- **효과:** 멈춤이 줄어드는지는 차량과 환경에 따라 다를 수 있습니다.

## 빌드

```sh
pip install ziglang
./build.sh
```

`dist/`에 NEMESIS 패키지와 USB 설치용 zip이 만들어집니다. ARM용 정적 바이너리(`arm-linux-musleabi`, Cortex-A7)라서 헤드유닛 라이브러리에 의존하지 않습니다.

`src/cpprobe.c`에는 진단 명령(`scan`, `mem`, `monitor`, `summary`)도 들어 있습니다. 이 패키지는 그중 `fix`, `fixstatus`, `scan`, `mem`, `stamp`를 씁니다.

## 출처 및 감사

- 원인 분석과 바이트 패턴: [Open-HMG/hmgapi-wireless-cp-aa](https://github.com/Open-HMG/hmgapi-wireless-cp-aa) 이슈 #25, PR #26
- 최초 수정과 국내 V039 빌드 처리: [xwtk/hmg_nemesis](https://github.com/xwtk/hmg_nemesis) (Enhanced Phone Projection), [xwtk/projection.carplay-aa](https://github.com/xwtk/projection.carplay-aa)
- 국내 무선 CarPlay: [StopDragon/korea-projection](https://github.com/StopDragon/korea-projection)
- 패키지 형식: [NEMESIS Wiki – Packages](https://github.com/xwtk/hmg_nemesis/wiki/Packages)

이 저장소의 코드는 위 프로젝트의 코드를 복사하지 않고 새로 작성했습니다. 바이트 패턴과 원인 분석은 위 프로젝트에서 공개한 내용을 따랐습니다.

## 라이선스

[MIT](LICENSE)
