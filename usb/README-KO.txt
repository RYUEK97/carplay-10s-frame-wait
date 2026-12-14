CarPlay 10s Frame Wait 1.0.2 (local.carplay.wait10s) - 단독 설치용

[설치]
NEMESIS.data 와 packages 폴더를 FAT32 USB 루트에 복사 -> 차에 연결 -> 설치 확인
설치 후 헤드유닛 재시작 권장 (CarPlay 연결 전에 적용되도록)

[동작]
CarPlay 프로세스(com.daudio.app.dipo)의 메모리에서만 200ms 프레임 대기를 10초로 바꿈.
/system 파일은 건드리지 않음. 순정 패턴이 정확히 맞을 때만 쓰고, 아니면 아무것도 안 함.

[확인]
NEMESIS > My Packages > CarPlay 10s Frame Wait > Launch -> 토스트
  적용됨: 실행 중 메모리 10초 / 아직 200ms / 적용 안 함(패턴 불일치)
  USB가 꽂혀 있으면 cp10s-logs/날짜-시간/ 에 status.txt, events.log, fix.log 저장
기록(기기 안): /data/nemesis/logs/local.carplay.wait10s/events.log
  PATCHED 적용, ALREADY 이미 10초, REFUSE 안 씀, FAIL 쓰기 실패

[되돌리기]
패키지 제거 후 재시작
