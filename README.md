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

- 드래그&드롭 / 파일 열기 / 탐색기에서 열기: 어떤 방식으로 열든 바로 재생되고, 여러 개면 나머지는 재생목록에 들어갑니다. 변환이 필요한 드롭 파일은 재생하면서 백그라운드로 복사해 오며, 임시 복사본은 파일 교체/프로그램 종료 시 삭제됩니다. 변환 결과물은 파일로 저장되지 않습니다
- 재생/일시정지, 탐색, 배속(0.5~2x), 볼륨, 전체화면, 단축키(스페이스, ←/→ 10초, F, M)
- 자막 파일(.srt/.vtt) 불러오기, 내장 텍스트 자막 트랙 선택
- 오디오 트랙 선택
- 파일 연결(탐색기에서 EasyPlayer로 열기)은 기본 꺼짐. 플레이어 안 **파일 연결** 버튼으로 직접 켤 때만 등록합니다(기본 프로그램은 바꾸지 않음)
- **모든 포맷 재생(v1.1.0)**: 내장 ffmpeg가 크롬이 못 여는 파일을 실시간 변환합니다.
  AVI/WMV/TS/FLV/HEVC 영상, AC3/DTS 오디오도 재생됩니다.
  재생 모드(직접/리먹스/오디오 변환/전체 변환)는 파일마다 자동 결정됩니다.

## 제약

- 변환 재생은 CPU/GPU를 사용합니다. 하드웨어 인코더(NVENC/QSV/AMF)가 있으면 우선 사용합니다.
- 이미지 자막(PGS/VobSub)은 표시할 수 없습니다. 텍스트 자막만 됩니다.
- ffmpeg 동봉으로 설치 파일이 약 80MB대로 큽니다. (ffmpeg 9.1 essentials, GPLv3, LICENSE-ffmpeg.txt 포함)
- 번역 자막은 크롬 자막 버블로 표시되며 원문과 동시 표시는 안 됩니다.

## 빌드

```powershell
& "C:\Program Files\Microsoft Visual Studio\2022\Community\MSBuild\Current\Bin\MSBuild.exe" easyplayer.vcxproj /p:Configuration=Release /p:Platform=x64
& "D:\coding\visualstudio\package_dist.ps1" -InputPath "bin\Release" -ProjectDir "D:\coding\visualstudio\easyplayer" -Name "EasyPlayer" -Version "1.1.4" -MainExe "EasyPlayer.exe"
```
