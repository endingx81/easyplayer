# AI 에이전트 개발 행동 강령 및 실수 방지 지침 (Core Rules & Anti-Patterns)

**[경고] 본 문서는 단순 기능 설명서나 커밋 로그가 아닙니다.**
AI 에이전트(당신)가 개발 중 **실제로 저질렀던 치명적인 실수들을 박제하고 영구히 재발을 방지**하기 위한 강령입니다.
다른 프로젝트에서도 공통으로 적용되는 **공통 규칙 및 빌드 환경**이 최상단에 배치되어 있으므로, 새로운 작업을 진행하기 전 반드시 숙지하세요.
(공통 섹션은 `D:\coding\visualstudio\GEMINI.md`(워크스페이스 공통 배포 규칙)와
`clearMax`/`volumecontrol`/`easyzip`의 GEMINI.md 공통 규칙에서 가져와 EasyPlayer에 맞게 정리한 것이다.)

### 🚨 최우선 원칙 1: 코딩/개발 지시 수신 시 구현 전 계획(Plan) 사전 공유 필수 (선 계획, 후 구현)
- **철칙**: 사용자가 기능 추가, 버그 수정, 리팩토링 등 **코드베이스를 수정하는 코딩 작업을 지시할 때**, 임의로 코드를 곧바로 작성하거나 수정하는 구현 작업을 시작하기 전에 반드시 무엇을 어떻게 진행할 것인지 명확한 실행 계획(Plan)을 먼저 상세히 설명하고 진행할 것.
- **예외(실행/운영 명령 즉시 수행)**: 빌드, 테스트, 깃허브 업로드, 패키징, 릴리스 등록 등 **이미 동작과 목표가 명확한 실행/운영 명령(Operational Execution)**은 계획 확인 질문으로 사용자를 번거롭게 되묻지 말고 즉시 원스톱으로 실행할 것.
- **방지 목적**: 사전 계획 공유 없이 성급하게 코드를 수정하여 엉뚱한 방향으로 구현되거나 불필요한 시행착오와 번복이 발생하는 것을 원천 차단함.

### 🚨 최우선 원칙 2: 실수 발생 즉시 자발적 문서 박제 (사용자 요청 대기 절대 금지)
- **철칙**: 버그 수정이나 실패 수습이 완료되면, **사용자가 묻기 전에 무조건 작업 완료 단계에서 본 문서(GEMINI.md)에 '실제 실수'와 '방지 원칙'을 자동으로 기록**하고 그 사실을 함께 보고할 것. 사용자가 먼저 문서를 챙기게 만드는 것은 에이전트의 심각한 직무유기임.
- **지식 자동 업데이트**: 향후 개발을 진행하면서 특정 프로젝트에 국한되지 않는 **일반적인 Win32 C++ 개발, 성능 최적화, 혹은 UI/UX 개선 패턴**을 새롭게 발견하거나 구현하게 되면, 스스로 판단하여 '개발 규칙' 항목에 해당 내용을 자동으로 요약 및 추가할 것 (단, 너무 지엽적인 예외 사항은 억지로 추가하지 않음).

---

# 1. 모든 C++/Win32 프로젝트 공통 필수 규칙 (Global & Common Rules)

다른 프로젝트에서도 동일하게 준수해야 하는 최우선 공통 규칙들입니다.

### ⚙️ 빌드 및 CLI 명령어 규칙 (Build & Environment)
- **절대 경로 MSBuild 사용**: Windows 환경 변수(PATH)에 `msbuild`가 등록되어 있지 않으므로 터미널에서 직접 실행하지 말 것.
  반드시 Visual Studio 2022 Community MSBuild 절대 경로를 사용:
  `& "C:\Program Files\Microsoft Visual Studio\2022\Community\MSBuild\Current\Bin\MSBuild.exe" easyplayer.vcxproj /p:Configuration=Release /p:Platform=x64`
- **빌드 성공 100% 확인 후 보고**: 코드를 수정한 뒤에는 반드시 MSBuild 출력에서 **오류 0개, 경고 0개와 `.exe` 생성 성공**을 확인한 후에만 보고할 것.
  실행 중인 프로세스로 인한 `LNK1104`(exe 파일 잠금) 발생 시 프로세스 종료 후 재빌드를 완결할 것. 빌드 실패를 대충 넘기고 "수정 완료"라고 보고하는 것은 절대 금지.
- **Git 명령어 임의 실행 절대 금지**: 사용자의 명시적인 지시가 없는 한 `git diff`, `git log`, `git checkout`, `git reset` 등 Git 명령어를 절대 임의로 실행하지 말 것.
  (단, 사용자가 커밋/푸시를 지시한 작업 범위 안에서는 그 지시대로 수행한다. 사용자는 코딩/커밋을 직접 하지 못하므로 커밋은 에이전트 몫이다.)
- **테스트 파일/빌드 로그는 `D:\tmp\`에만**: 테스트 산출물, 스크래치 스크립트, 빌드 로그는 전부 `D:\tmp\`에 둘 것. `D:\` 루트나 프로젝트 폴더에 찌꺼기를 쌓지 말 것.
  `D:\tmp\`는 에이전트 전용 스크래치 공간이라 생성/삭제/정리를 사용자에게 묻지 않고 알아서 할 것.
- **설치는 사용자 몫**: 빌드/패키징까지는 에이전트가 끝내지만, 설치 자체와 실기 확인은 사용자가 한다. 에이전트가 임의로 설치해서 실행해버리지 말 것.

### 📦 배포 산출물(`dist`) 및 버전 규칙
- 최종 배포 산출물은 **프로젝트 루트 하위 `dist\` 폴더**에 아래 **단일 표준 2종만** 유지한다(구버전/비표준 파일은 삭제, 포터블 `*_Portable.zip` 생성 금지).
  1. `EasyPlayer_v<버전>_Setup.exe` (`easyinstall.exe` 생성)
  2. `EasyPlayer_v<버전>_Setup.zip` (위 `Setup.exe`를 압축한 파일)
- **원스톱 패키징 스크립트 사용**:
  ```powershell
  & "D:\coding\visualstudio\package_dist.ps1" -InputPath "<빌드_폴더_또는_exe>" -ProjectDir "D:\coding\visualstudio\easyplayer" -Name "EasyPlayer" -Version "<버전>" -MainExe "EasyPlayer.exe"
  ```
- **빌드 요청 = 설치 파일까지**: 사용자가 빌드를 요청하면 exe 빌드에서 멈추지 말고 `Setup.exe` + `Setup.zip` 패키징까지 끝낼 것.
- **버전 상향 동기화**: 코드/리소스 수정 및 배포가 발생하면 시맨틱 버저닝으로 버전을 올리고, `easyplayer.rc`의 `FILEVERSION`/`ProductVersion`과
  (자동 업데이트를 붙인 뒤에는) 업데이터 호출부의 현재 버전 문자열을 함께 갱신한 뒤 재빌드 + `package_dist.ps1`로 `dist\`를 재생성할 것.
- **서버 배포**: 다운로드 페이지는 GitHub Releases가 아닌 자체 서버 `https://ai-open.kr/programs/`를 사용한다.
  programs에 등록된 뒤에는 새 버전 패키징 후 `D:\coding\visualstudio\deploy_programs.ps1`로 서버 업로드·`index.html`·`versions.json` 갱신·HTTP 200 검증까지 수행한다.
  (단, 등록/업로드 시점은 사용자 지시를 따를 것. v1.0.0은 사용자 실기 확인 전이라 업로드하지 않았다.)

### 🎨 UI 공통 규칙
- **연보라(라이트 퍼플/연한 라벤더) 절대 금지**: 어떤 UI에도 쓰지 말 것. Material3 기본값 `0xFFE8DEF8`, Tailwind violet-50/100/200 같은 연한 보라 계열이 금지 대상이다.
  분홍/붉은색/진한 보라는 금지 아님. 파랑/중성 회백색/청록 계열을 쓸 것.
- **반쪽짜리 구현 금지**: 컨트롤을 추가하면 라이프사이클(생성/배치/리사이징/최소 크기 방어)까지 완결할 것. 텍스트가 잘리거나 창을 줄이면 깨지는 상태로 보고하지 말 것.
- **키보드 편의성**: 주요 조작은 단축키로도 가능하게 하고, 사용자가 실제로 쓰는 시나리오로 검증할 것.

### 🔤 인코딩 규칙
- **PowerShell 텍스트 파일 조작 시 UTF-8 강제**: `Out-File`/`Add-Content` 등에 `-Encoding UTF8`를 명시할 것(기본 인코딩이면 한글 깨짐).
- **배치 파일(.bat)에 한글이 들어가면 CP949(EUC-KR)로 저장**할 것. 아니면 배치 주석/메시지는 100% 영문 ASCII로 작성할 것.
- **`std::wofstream` 사용 절대 금지**: 기본 로케일에서 한글 포함 시 변환 실패로 파일 쓰기가 중단되는 참사가 있었다.
  반드시 UTF-8 변환(`WideCharToMultiByte(CP_UTF8, ...)`)을 거쳐 `std::ofstream` + 바이너리로 출력할 것.
- **C++ 한 줄 주석 끝에 단독 역슬래시(`\`) 금지**: 전처리기가 다음 줄을 주석으로 삼키는 line-splicing 버그 방지.
- **Windows 헤더 min/max 매크로 충돌 방지**: `#define NOMINMAX`를 지정하거나 삼항 연산자를 쓸 것.

### 🧵 스레드/동기화 규칙
- 뮤텍스(Lock) 내부에서는 디스크/네트워크 시스템 콜을 배제하고 순수 메모리 조회/삽입만 수행할 것.
- 워커 스레드에서 COM(Shell/WIC 등)을 쓸 때는 `CoInitializeEx`/`CoUninitialize`를 쌍으로 호출하되,
  `S_FALSE`(이미 초기화됨)를 성공으로 오판해 남의 COM을 언로드하지 않도록 `hr == S_OK`인 경우에만 해제할 것.

---

# 2. EasyPlayer 프로젝트 고유 설계 결정 (Project-Specific)

### 🎯 목적과 확정된 방식 (2026-12-19)
- **목적**: 영상 재생 중 크롬 접근성 **실시간 자막(Live Caption) + 실시간 번역(Live Translate)**으로 한국어 자동 번역 자막을 띄우는 미디어 플레이어.
  자막 추출/자막 파일 생성은 **필요 없다고 사용자가 확정**했다(2026-12-19). 자막 텍스트를 코드가 받아오는 기능은 만들지 않는다.
- **채택 방식**: 네이티브 런처 exe(C++ Win32 단일 exe)가 127.0.0.1 로컬 HTTP 서버를 띄우고,
  설치된 **진짜 Google Chrome**을 `--app=http://127.0.0.1:<port>/<토큰>/ --user-data-dir=%LOCALAPPDATA%\EasyPlayer\ChromeProfile` 앱 모드로 실행한다.
  플레이어 페이지(HTML/JS, exe 내장)에서 영상이 재생되면 크롬이 번역 자막 버블을 띄운다.
- **WebView2/CEF/Electron 내장이 안 되는 이유**: 그건 Chromium 엔진만 들어간 것이고, 실시간 자막 음성 인식 엔진(SODA)과 언어 모델은
  구글 크롬 전용(비공개)이라 Chromium 코드에 플래그가 있어도 모델/백엔드가 없어 동작하지 않는다.
  그래서 "크롬을 프로그램 안에 박는" 게 아니라 "진짜 크롬을 앱 창처럼 띄우는" 방식이 유일한 정식 경로다.
- **크롬 창을 SetParent로 박아 넣지 않는 이유**: 포커스/리사이즈/DPI/전체화면/종료 처리가 깨지기 쉬움. `--app` 창 자체를 EasyPlayer 창으로 쓰는 게 안정적이다.

### 🔑 핵심 구현 결정
- **전용 크롬 프로필**: `%LOCALAPPDATA%\EasyPlayer\ChromeProfile`. 사용자의 평소 크롬 프로필과 분리되어 설정이 섞이지 않는다.
- **프로필 설정 심기(Seeding)**: 프로필이 처음 만들어질 때만 `Default\Preferences`에 아래 설정을 심는다.
  기존 Preferences가 있으면 **절대 덮어쓰지 않는다**(사용자 설정 보호).
  키 이름은 Chromium 소스 `components/live_caption/pref_names.h`로 확인함:
  - `accessibility.captions.live_caption_enabled` = true
  - `accessibility.captions.live_translate_enabled` = true
  - `accessibility.captions.live_translate_target_language` = "ko"
  - (원본 언어 키는 `accessibility.captions.live_caption_language`. 언어 팩 다운로드는 크롬이 해야 해서 심지 않음)
- **로컬 서버 보안**: URL에 랜덤 토큰(32자리 hex)을 포함해 다른 로컬 페이지/프로세스의 접근을 차단한다. 서버는 127.0.0.1에만 바인딩.
- **영상 스트리밍**: 명령줄로 받은 파일을 Range 요청(206 Partial Content) 지원으로 서빙해 탐색(seek)이 되게 한다.
  드래그&드롭 파일은 브라우저 File API(object URL)로 재생한다.
- **수명 관리(heartbeat)**: 크롬이 기존 프로세스에 실행을 넘기고 런처가 띄운 chrome 프로세스가 바로 끝날 수 있으므로,
  런처 수명을 chrome 프로세스에 묶지 않는다. 플레이어 페이지가 5초마다 heartbeat를 보내고,
  페이지 닫힘(`/bye`) 후 3초, 또는 heartbeat 45초 이상 끊기면(시작 후 60초 유예) 런처/서버가 종료된다.
- **연결 프로그램 등록**: 실행 시 HKCU에 `EasyPlayer.Video` ProgId와 확장자별 `OpenWithProgids`를 등록한다.
  기본 프로그램(기본값)을 강탈하지는 않는다. 관리자 권한 불필요.
- **크롬 미설치 시**: 한국어 메시지박스로 크롬 설치를 안내하고 종료한다. 이유 없는 실패 금지.
- **자동 업데이트(AiOpenUpdater) 미적용(v1.0.0)**: ai-open.kr/programs 등록 전이라 붙이지 않았다.
  등록 후 `D:\coding\visualstudio\common\AiOpenUpdater.h` 연동을 검토할 것.

### ⚠️ 알려진 제약 (사용자에게 안내할 것)
- PC에 **Google Chrome 설치 필수**. 크롬 업데이트/정책 변경의 영향을 받는다.
- **코덱 제약**: 크롬이 재생 가능한 것만 된다. H.264 MP4, H.264+AAC MKV, WebM은 잘 됨.
  HEVC는 그래픽카드 하드웨어 디코딩 의존, **AC3/DTS 오디오는 소리 안 남**, AVI/WMV 재생 불가.
- **원문+번역 동시 표시 불가**: 크롬 자막 버블은 번역문만(또는 원문만) 보여준다. 버블 위치/모양은 크롬이 정한다(드래그는 가능).
- **첫 실행 설정 필요할 수 있음**: 설정을 심어둬도 언어 팩(일본어/영어 등) 다운로드와 토글 확인은
  처음 한 번 크롬 설정 > 접근성에서 사용자가 해야 할 수 있다. 플레이어 안내 오버레이가 이 순서를 안내한다.
- 자막 파일(.srt/.vtt) 불러오기는 지원하지만, 크롬 번역 버블과 동시에 뜨면 화면에 자막이 두 겹으로 보일 수 있다.

### 🔭 개선사항 / 남은 확인 항목
- [ ] **사용자 실기 확인**: 설치 → 영상 열기 → (필요 시) 크롬 접근성 설정에서 실시간 자막/번역 켜기 + 언어 팩 추가 →
      일본어/영어 영상에서 한국어 번역 자막 버블이 실제로 뜨는지. 설정 심기만으로 토글이 켜지는지, 언어 팩 자동 다운로드가 되는지도 함께 확인.
- [ ] **ffmpeg 실시간 변환 연동**: AC3/DTS·AVI·HEVC 등 크롬이 못 여는 파일을 ffmpeg로 실시간 remux/transcode해서 서빙하면 코덱 제약 해소 가능.
      단, ffmpeg 바이너리 동봉 용량/라이선스, 탐색 시 변환 재시작 처리 등 복잡도가 큼. 사용자 요구가 있을 때 진행.
- [ ] **ai-open.kr/programs 등록 + AiOpenUpdater 연동**: 실기 확인 후 사용자 지시가 있을 때.
- [ ] 재생 위치 기억(이어보기), 최근 파일 목록, 자막 싱크 조절 등 플레이어 편의 기능은 요구 시 추가.
- [ ] 크롬 프로필 설정이 이미 있는 경우(심기 건너뜀)에도 번역이 꺼져 있으면 안내 오버레이로 유도되는지 확인.

### 🧪 검증 방법
- GUI를 띄우지 않는 스모크 테스트: `EasyPlayer.exe --selftest <영상파일>`로 서버만 띄우고
  `PORT=... TOKEN=...` 출력을 받아 페이지/playlist.json/Range(206) 응답을 확인한 뒤 `/bye`로 종료시킨다.
- 실시간 자막 버블 자체는 SSH 세션(세션 0)에서 확인할 수 없다. **반드시 사용자 실기 확인**이 필요하다.
  확인 안 된 것을 "된다"고 보고하지 말 것.

---

# 3. 실수 기록 (Mistake Log)

- **2026-12-19 v1.0.0 첫 빌드 시행착오 3건**
  1. `WIN32_LEAN_AND_MEAN` 상태에서는 `windows.h`가 CryptoAPI를 포함하지 않아 `HCRYPTPROV` 등이 미선언 오류 → `#include <wincrypt.h>` 명시 필요.
  2. 매니페스트를 `.rc`에 `RT_MANIFEST`로 넣으면 VS 자동 생성 매니페스트와 중복되어 `CVT1100` 오류.
     다른 프로젝트(easyinstall) 관례대로 `.rc`에 넣지 말고 vcxproj의 `<Manifest><AdditionalManifestFiles>` + `<Manifest Include=...>`로 지정할 것.
  3. GUI 서브시스템 exe의 `--selftest` 출력은 `AttachConsole`+`CONOUT$`만으로는 부모 콘솔이 없을 때(Start-Process 리다이렉트) 사라진다.
     테스트 정보는 `--selftest-info=<파일>`로 파일에 쓰는 경로를 함께 둘 것.
  - 검증 완료(2026-12-19): `--selftest` 스모크 테스트로 페이지 200, playlist.json, Range 206(Content-Range 정확), 잘못된 토큰 403, `/bye` 후 프로세스 종료 확인.
    실제 번역 자막 버블은 사용자 실기 확인 대기.
