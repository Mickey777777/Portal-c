# ![Portal-c](assets/portal-c-header.webp)

<p align="center">
  <img src="assets/badge-c11.svg" alt="C11">
  <img src="assets/badge-linux.svg" alt="Linux">
  <img src="assets/badge-wsl2.svg" alt="WSL2">
</p>

## 팀원 소개

<div align="center">

| [박우현](https://github.com/Mickey777777) | [김선우](https://github.com/tjsdn9138) |
|:---:|:---:|
| 2025005847 | 2025013139 |
| <img src="https://github.com/Mickey777777.png?size=320" width="144" height="144" alt="박우현 GitHub 프로필 사진"> | <img src="https://github.com/tjsdn9138.png?size=320" width="144" height="144" alt="김선우 GitHub 프로필 사진"> |
| **개발 총괄** | **Windows 환경 개발 · QA · 발표** |
| 포탈 물리와 터미널 렌더링, 2인 협동 통신, 입력 처리와 테스트 구현을 주도했어요. | Windows 환경에서 게임을 개발·테스트하고, 플레이 피드백 정리와 최종 발표를 맡았어요. |

</div>

## 게임 소개

Portal-c는 터미널에서 하는 1인칭 퍼즐 게임이에요. 주어진 포탈 건을 이용해 출구에 도착하면 끝!

![메인 로비에서 상자가 두 포탈 사이를 오가는 모습](assets/portal-c-lobby.gif)

혼자 하는 캠페인과 친구와 함께 플레이하는 멀티플레이 스테이지가 있어요.

| 캠페인 스테이지 선택 | 멀티플레이 화면 |
|:---:|:---:|
| [![First Rift를 선택했을 때 보이는 스테이지 지도](assets/portal-c-campaign-menu.png)](assets/portal-c-campaign-menu.png) | [![참가할 방을 선택했을 때 보이는 인원과 첫 스테이지](assets/portal-c-coop-lobby.png)](assets/portal-c-coop-lobby.png) |

## 게임 규칙

![흰 바닥에 파란 포탈, 맞은편 벽에 주황 포탈을 설치한 스테이지](assets/portal-c-momentum.webp)

- 포탈은 벽, 바닥, 천장의 흰 패널에 설치할 수 있어요.
- 버튼을 밟거나 그 위에 상자를 올려 길을 열어 봐요.
- 발사대를 타면 앞으로 빠르게 날아갈 수 있어요!
- **산성 웅덩이**에 빠지면 시작 지점에서 다시 시작해요.

### 조작 키

| 동작 | 키보드·마우스 | 게임패드(Xbox 기준) |
|---|---|---|
| 이동 | <kbd>W</kbd> <kbd>A</kbd> <kbd>S</kbd> <kbd>D</kbd> | 왼쪽 스틱 |
| 시점 조작 | 마우스 또는 방향키 | 오른쪽 스틱 |
| 점프 | <kbd>Space</kbd> | A |
| 파란 포탈 발사 | 왼쪽 클릭 또는 <kbd>Z</kbd> | LB 또는 X |
| 주황 포탈 발사 | 오른쪽 클릭 또는 <kbd>X</kbd> | RB 또는 B |
| 상자 들기·놓기 | <kbd>E</kbd> | Y |
| 포탈 둘 다 닫기 | <kbd>C</kbd> | 오른쪽 스틱 클릭(R3) |
| 클리어 화면에서 계속 | <kbd>Enter</kbd> | A (협동에서는 방장) |
| 일시 정지 메뉴 | <kbd>Esc</kbd> | Start |

### 2인 멀티플레이

![한 사람이 버튼을 밟고 있는 동안 팀원이 열린 문을 지나가는 모습](assets/portal-c-co-op.webp)

각자 포탈을 쓸 수 있어요. 팀원이 열어 둔 포탈로도 건너갈 수 있어요.

답답한 친구가 있다고요? <kbd>Q</kbd>를 눌러 위치를 알려 주세요!

두 사람 모두 출구에 도착해야 스테이지를 깰 수 있어요.

## 빌드와 실행

### 권장 터미널과 화면 크기

게임은 Linux 또는 WSL2에서 실행하고, 터미널은 UTF-8과 256색을 지원해야 해요. 아래 버전을 사용해야 게임을 원활하게 플레이할 수 있어요.

| 운영 체제 | 권장 터미널 |
|---|---|
| Windows | [Windows Terminal](https://learn.microsoft.com/ko-kr/windows/terminal/install) **1.25 이상** |
| macOS | [iTerm2](https://iterm2.com/downloads.html) **3.5.6 이상** 또는 [kitty](https://sw.kovidgoyal.net/kitty/binary/) **0.20.0 이상** |

기본 최소 창 크기는 **가로 170열 × 세로 50행**이에요. 특정 기믹을 활용해야하는 맵에서는 **80열 × 24행**까지 줄일 수 있어요.

### Step 1. 빌드 도구 설치(Ubuntu 기준)

```sh
sudo apt install git build-essential
```

### Step 2. 소스 코드 다운로드

```sh
git clone https://github.com/Mickey777777/Portal-c.git
cd Portal-c
```

### Step 3. 빌드 및 실행

```sh
make
./portal-c
```

`make`로 게임과 멀티플레이 서버(`portal-server`)를 함께 빌드해요. 혼자 플레이하려면 **Campaign → First Rift**를 선택해요.

WSL에서 Windows에 연결한 Xbox 패드를 쓰려면 다음 명령을 실행해요.
MinGW는 Windows용 C 프로그램을 빌드할 때만 필요해요.

```sh
sudo apt install gcc-mingw-w64-x86-64
make wsl-pad
./portal-c --pad
```

스틱을 움직이거나 A 버튼을 눌러 입력을 확인하고 Ctrl+C로 돌아와요.
게임을 다른 폴더에 복사할 때는 함께 빌드된 `portal-pad.exe`를 `portal-c`와 같은 폴더에 두어야 해요.

### 멀티플레이 접속

1. 두 사람 모두 접속할 수 있는 Linux 컴퓨터에서 `./portal-server`를 실행해요. 서버 화면에 접속 주소가 출력돼요. 기본 포트는 TCP 4620이에요.
2. 각자 `./portal-c`를 실행하고 **Co-op escape**에서 같은 서버 주소를 입력해요. 한 컴퓨터에서 서버와 게임 두 개를 함께 띄웠다면 `127.0.0.1`로 접속할 수 있어요.
3. 한 사람이 **Open a room**에서 스테이지를 고르면 팀원은 방 목록에서 `Join <이름>`을 선택해요.

명령줄에서 바로 방을 열거나 다른 방에 참가할 수도 있어요. (`127.0.0.1`을 실제 서버 주소로 바꾸고 실행해 주세요!)

```sh
./portal-c --server 127.0.0.1 --host   # 방 열기
./portal-c --server 127.0.0.1 --join   # 방 참가
```

## 스테이지 에디터

**Custom levels & editor → + Create a new level**을 고르면 새 스테이지를 만들 수 있어요. 위에서 내려다본 지도에 벽, 발사대, 상자를 **마음대로** 놓아 봐요.

![스테이지 에디터에서 새 스테이지를 선택하면 보이는 기본 지도와 크기](assets/portal-c-editor-menu.png)

- <kbd>Tab</kbd>이나 마우스 휠로 브러시를 고르고 <kbd>Space</kbd>로 한 칸씩 칠해요.
- 마우스 왼쪽 버튼으로 드래그하면 여러 칸을 한 번에 칠해요. 지울 때는 오른쪽 버튼으로 드래그해요.
- 소문자 <kbd>t</kbd>를 누르면 만들던 스테이지를 바로 플레이할 수 있어요. <kbd>Ctrl</kbd>+<kbd>S</kbd>로 저장하면 나중에 에디터 메뉴에서 다시 열 수 있어요.
- 멀티플레이 스테이지를 만들 때는 대문자 <kbd>T</kbd>로 두 번째 시작 위치를 찍고 저장해요. **Open a room**에서 이 스테이지를 고르면 팀원이 방에 들어올 때 파일이 자동으로 전송돼요.

직접 만든 스테이지는 `~/.portal-c/levels/`에 `.lvl` 텍스트 파일로 저장돼요. 기본 스테이지도 같은 형식이에요. [캠페인 스테이지](levels/) · [멀티플레이 스테이지](levels/coop/)

파일 하나만 플레이하려면 `--play` 뒤에 경로를 넣어요.

```sh
./portal-c --play levels/01_first_rift.lvl
```

## 리플레이와 기록

혼자서 스테이지를 깬 뒤 결과 화면에서 <kbd>V</kbd>를 누르면 방금 한 플레이를 다시 볼 수 있어요.

- **Replays**에서 마지막 플레이와 스테이지별 최고 기록 리플레이를 골라 봐요. 재생 중에는 <kbd>Space</kbd>로 잠시 멈추거나 <kbd>+</kbd>와 <kbd>-</kbd>로 속도를 바꿀 수 있어요.
- **Records**에서 스테이지별 최단 시간과 당시 발사 횟수, 총 시도·통과 횟수를 확인할 수 있어요. 멀티플레이에서는 팀 기록만 저장돼요.

| 리플레이 | 기록 |
|:---:|:---:|
| [![리플레이 목록에서 Heavy Lifting의 마지막 플레이를 선택한 화면](assets/portal-c-replays-menu.png)](assets/portal-c-replays-menu.png) | [![기록 메뉴에서 Heavy Lifting의 최고 기록과 통과 횟수를 확인하는 화면](assets/portal-c-records-menu.png)](assets/portal-c-records-menu.png) |

마지막 리플레이는 `./portal-c --replay ~/.portal-c/replays/last.rpl`로 바로 재생할 수 있어요.

## 문제 해결

| 증상 | 해결 방법 |
|---|---|
| 글자가 깨지거나 메뉴 색이 이상해요 | 글자가 깨지면 `./portal-c --ascii`, 색이 이상하면 `./portal-c --256`으로 실행해요. |
| 키를 뗐는데도 계속 걸어요 | 터미널에서 키를 뗐다는 신호가 감지되지 않으면 메인 메뉴에 `KEYBOARD WARNING`이 표시돼요. 첫 플레이 안내에서 <kbd>Enter</kbd>나 <kbd>Space</kbd>를 누르면 계속할 수 있어요. 이동 중에는 <kbd>B</kbd>나 <kbd>Backspace</kbd>로 즉시 멈출 수 있어요. |
| 창 가장자리에서 시점이 계속 돌아가요 | 포인터를 가운데로 옮겨요. <kbd>[</kbd>와 <kbd>]</kbd>로 감도를 바꾸거나 방향키로 시점을 돌릴 수도 있어요. |
| SSH에서 화면이 끊겨요 | [최소 화면 크기](#권장-터미널과-화면-크기) 이상을 유지하면서 창을 줄이거나 글자를 키우면 전송량이 줄어요. 프레임률은 `~/.portal-c/perf.log`에서 확인할 수 있어요. |
| 게임패드가 반응하지 않아요 | `./portal-c --pad`로 장치와 버튼 입력을 확인해요. WSL2에서는 Windows에 연결한 Xbox 패드도 쓸 수 있어요. |
| 멀티플레이 서버에 접속이 안 돼요 | 서버가 켜져 있는지, 주소와 포트가 맞는지 확인해요. 버전 오류가 뜨면 두 사람의 게임과 서버를 같은 커밋에서 다시 빌드해요. |

전체 실행 옵션은 `./portal-c --help`와 `./portal-server --help`에서 확인할 수 있어요.

## 설계

### 게임 루프와 화면 출력

```mermaid
flowchart TD
    accTitle: 게임 입력부터 터미널 출력까지
    accDescr: 게임 루프가 입력 스레드의 이벤트나 리플레이 입력을 받아 타이머에 맞춰 물리를 계산해요. 렌더러는 갱신된 상태를 그리고 터미널에는 바뀐 칸만 보내요.
    Devices["키보드 · 마우스 · 게임패드"] --> Input["입력 스레드"]
    Input -->|이벤트 큐| Loop["게임 루프"]
    Timer["timerfd · 초당 60틱"] --> Loop
    Replay["리플레이 파일"] -.->|재생 시 입력| Loop
    Loop --> Physics["물리 계산 · 게임 상태 갱신"]
    Physics -->|게임 상태| View["레이캐스팅 · 블록 문자 변환"]
    View -->|달라진 칸만 출력| Terminal["터미널 화면"]
```

물리는 초당 60번 계산해요. 화면은 터미널이 다음 프레임을 받을 준비가 됐을 때 그려요. [게임 루프](client/play.c) · [렌더러](client/view.c)

### 멀티플레이 통신

두 사람 모두 같은 서버에 접속해요. 각자의 게임이 움직임을 계산하고, 서버는 스테이지 파일과 플레이어 상태를 중계해요. [방 접속](client/lobby.c) · [중계 서버](server/server.c)

```mermaid
sequenceDiagram
    accTitle: 멀티플레이 방 생성부터 플레이 중 상태 전달까지
    accDescr: 두 게임이 같은 서버에 접속해요. 방장이 서버를 통해 팀원에게 스테이지를 보내고, 플레이 중에도 두 사람의 상태가 서버를 거쳐 전달돼요.
    participant H as 방장
    participant S as portal-server
    participant G as 팀원
    H->>S: 방 열기
    G->>S: 방 참가
    H->>S: 스테이지 파일
    S->>G: 스테이지 파일 전달
    Note over H,G: 팀원이 준비되면 방장이 시작 신호를 보내요
    loop 플레이 중
        H->>S: 방장의 위치 · 포탈 · 상자 상태
        S->>G: 방장의 상태 전달
        G->>S: 팀원의 위치 · 포탈 · 상자 상태
        S->>H: 팀원의 상태 전달
    end
```

## 테스트와 기여

수업 제출용 C 소스 묶음은 `make submission`으로 만들어요. 결과는 `build/Portal-c-source.tar.gz`에 저장돼요. 압축을 푼 뒤 `cd Portal-c`에서 `make`와 `make test`를 실행할 수 있어요.

`make test`는 네 가지 C 테스트를 실행해요. 캠페인 10개의 리플레이가 원래 플레이와 같은 틱에 끝나는지, 2인 시뮬레이션에서 협동 9개를 모두 풀 수 있는지 확인해요. 키보드 상태 처리, 화면 출력 속도 조절, 게임패드 입력도 검사해요.

발표용 C 코드 줄 수는 `make lines`로 확인해요. Ubuntu에서는 `sudo apt install cloc`로 집계 도구를 설치해요. 과제 지정 명령인 `cloc --include-lang=C .`는 저장소 전체에서 C로 분류된 파일의 주석과 빈 줄을 제외해요. 게임과 서버, Windows 패드 도우미와 테스트는 C로 작성했어요.

작업 브랜치는 `main`에서 만들고 이름은 `Prefix/kebab-case` 형식으로 지어요. 커밋 제목은 Conventional Commits 형식을 따라요. PR을 열기 전에 `make`와 `make test`가 통과하는지 확인해요. [PR 양식](.github/pull_request_template.md)

![](assets/portal-c-footer.webp)
