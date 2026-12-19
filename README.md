# EasyPlayer

크롬 실시간 자막 + 실시간 번역으로 **한국어 자동 번역 자막**을 띄우는 Windows 미디어 플레이어.

## 동작 방식

- 네이티브 런처(`EasyPlayer.exe`, C++ Win32 단일 exe)가 127.0.0.1 로컬 서버를 띄우고,
  설치된 Google Chrome을 전용 프로필 + 앱 모드(`--app`)로 실행합니다.
- 플레이어에서 영상이 재생되면 크롬의 실시간 자막이 음성을 인식하고,
  실시간 번역이 한국어로 번역한 자막을 화면에 띄웁니다.
- WebView2/CEF 내장으로는 크롬 실시간 자막(SODA)이 동작하지 않기 때문에 이 방식을 사용합니다.
  자세한 설계 결정은 [GEMINI.md](GEMINI.md) 참고.

## 요구 사항

- Windows 10/11 x64
- **Google Chrome 설치 필수**

## 처음 한 번 설정

1. EasyPlayer 실행 후 영상 열기
2. 번역 자막이 안 뜨면 플레이어 안의 **자막 설정 열기** 버튼을 누르기
   (EasyPlayer 전용 크롬 프로필의 접근성 설정 창이 따로 열립니다.
   플레이어 창에는 주소창이 없고, 평소 쓰는 크롬에서 설정해도 프로필이 달라 적용되지 않습니다)
3. 그 창에서 **실시간 자막** 켜기, **실시간 번역** 켜고 번역 언어를 **한국어**로 선택
4. 자막 언어 관리에서 영상 언어(일본어/영어 등) 언어 팩 추가

전용 프로필(`%LOCALAPPDATA%\EasyPlayer\ChromeProfile`)에 저장되어 다음부터는 자동으로 켜집니다.

## 기능

- 드래그&드롭 / 파일 열기, 재생목록(여러 파일)
- 재생/일시정지, 탐색, 배속(0.5~2x), 볼륨, 전체화면, 단축키(스페이스, ←/→ 10초, F, M)
- 자막 파일(.srt/.vtt) 불러오기
- 탐색기 "연결 프로그램"에 EasyPlayer 등록(기본 프로그램은 바꾸지 않음)

## 제약

- 크롬이 재생 가능한 코덱만 지원: H.264 MP4/MKV, WebM 등.
  AC3/DTS 오디오는 소리가 안 나고, AVI/WMV는 재생되지 않습니다.
- 번역 자막은 크롬 자막 버블로 표시되며 원문과 동시 표시는 안 됩니다.

## 빌드

```powershell
& "C:\Program Files\Microsoft Visual Studio\2022\Community\MSBuild\Current\Bin\MSBuild.exe" easyplayer.vcxproj /p:Configuration=Release /p:Platform=x64
& "D:\coding\visualstudio\package_dist.ps1" -InputPath "bin\Release" -ProjectDir "D:\coding\visualstudio\easyplayer" -Name "EasyPlayer" -Version "1.0.0" -MainExe "EasyPlayer.exe"
```
