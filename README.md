# Chat

Linux 콘솔에서 동작하는 다중 사용자 TCP 채팅 프로그램입니다. C 클라이언트와 멀티스레드 C 서버가 고정 크기 `Message` 구조체를 주고받으며, MySQL에 회원·채팅방·메시지 이력을 저장합니다.

## 주요 기능

- 회원가입, 로그인, 로그아웃 및 ID/비밀번호 변경
- 공개 채팅, 채팅방 생성·입장·퇴장, 방별 채팅
- 접속 사용자 및 채팅방 목록 조회
- 닉네임을 이용한 1:1 귓속말
- 비밀번호 SHA-256 해시 저장
- 최대 100개 클라이언트의 스레드 기반 동시 처리
- 동일 IP의 중복 접속 제한

## 구조

```text
Chat/
├─ DB.txt                 # chat_db 스키마와 초기 데이터
├─ 실행.txt               # Linux 빌드/실행 명령
└─ project/
   ├─ protocol.h          # 메시지 타입과 공통 패킷 구조
   ├─ server.c            # TCP 서버, 세션·채팅방·DB 처리
   ├─ client.c            # 콘솔 UI, 송신 및 수신 스레드
   ├─ Server              # 기존 Linux 실행 파일
   └─ Client              # 기존 Linux 실행 파일
```

## 동작 방식

1. 서버가 MySQL에 연결하고 공개 채팅방 ID를 조회한 뒤 지정 포트에서 접속을 기다립니다.
2. 클라이언트가 서버에 연결하고 별도 수신 스레드를 시작합니다.
3. 회원가입 시 서버가 비밀번호를 SHA-256으로 해시하여 저장합니다.
4. 로그인 이후 공개방 또는 선택한 채팅방의 메시지를 송수신합니다.
5. 서버는 `chatroom_user`로 참가 관계를 관리하고 `chat_message`에 방 메시지를 기록합니다.

전송 단위는 `protocol.h`의 `Message` 구조체입니다. 주요 필드는 메시지 타입, 사용자 ID, 비밀번호, 닉네임/대상, 본문, 방 ID·이름, 타임스탬프입니다. 구조체를 그대로 송수신하므로 클라이언트와 서버는 같은 ABI와 헤더를 사용해야 합니다.

## 요구 사항

- Linux 또는 POSIX 호환 환경
- GCC
- MySQL/MariaDB 서버 및 개발 라이브러리
- OpenSSL 개발 라이브러리
- POSIX Threads

Ubuntu 계열의 예시는 다음과 같습니다.

```bash
sudo apt install build-essential default-libmysqlclient-dev libssl-dev mysql-server
```

## DB 준비

MySQL에서 `DB.txt`를 실행합니다.

```bash
mysql -u root -p < DB.txt
```

스크립트는 `chat_db`와 `user`, `chatroom`, `chatroom_user`, `chat_message` 테이블을 만들고 테스트 계정 `admin / 1234` 및 공개 채팅방을 추가합니다.

서버를 빌드하기 전에 `project/server.c` 상단의 `DB_HOST`, `DB_USER`, `DB_PASS`, `DB_NAME`, `DB_PORT`를 실제 환경에 맞게 변경하세요. 현재 소스에는 개발용 DB 비밀번호가 하드코딩되어 있으므로 운영 환경에서는 환경 변수나 별도 설정 파일로 분리하는 것이 안전합니다.

## 빌드 및 실행

```bash
cd project
gcc server.c -o Server -I/usr/include/mysql -lmysqlclient -lssl -lcrypto -lpthread
gcc client.c -o Client -lpthread
```

서버를 먼저 실행합니다. 포트를 생략하면 `8080`을 사용합니다.

```bash
./Server 8080
```

다른 터미널에서 클라이언트를 실행합니다.

```bash
./Client
```

클라이언트의 기본 접속 대상은 `127.0.0.1:8080`입니다. 다른 PC의 서버에 연결하려면 `project/client.c`의 서버 주소 설정을 수정한 뒤 다시 빌드해야 합니다.

## 사용 흐름

로그인 후 숫자 메뉴로 방 생성, 방 나가기, 사용자/방 목록 조회, 방 입장, 귓속말, 회원 정보 변경, 로그아웃을 수행합니다. 일반 문자열을 입력하면 현재 방으로 채팅을 전송하고, `m`을 입력하면 메뉴를 다시 표시합니다.

## 참고 및 제한 사항

- 비밀번호는 SHA-256으로 해시되지만 별도 salt는 사용하지 않습니다.
- SQL 문자열을 직접 조합하는 코드가 일부 있으므로 외부 공개 전 입력 검증과 prepared statement 적용이 필요합니다.
- 패킷에 버전, 네트워크 바이트 순서, 구조체 패딩 규약이 없습니다. 서로 다른 컴파일러·아키텍처 간 호환이 필요하면 명시적 직렬화 형식으로 바꾸는 것이 좋습니다.
- 저장소의 `Client`, `Server`는 기존 빌드 산출물입니다. 소스 변경 후 다시 빌드하세요.
