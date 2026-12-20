#pragma once
// EasyPlayer player page (embedded). UTF-8.
// v1.1.16: in fullscreen the control bar auto-hides (overlay on
// the video; mouse move shows it, 2.5s idle hides it and the
// cursor; paused/settings/menu/mouse-on-bar keeps it visible).
// v1.1.13: playlist window narrow + docked right with magnet
// (launcher side), caption-settings button shows a loading
// spinner while the settings page opens.
// v1.1.12: volume slider widened 50% (56px -> 84px, user request).
// v1.1.11: update notice. The launcher checks versions.json at
// startup and every 30 min; a newer version only shows an update
// button on the main bar (no popup during playback). Clicking it
// opens the settings window's update section (current version,
// manual check, install button); the launcher downloads, verifies
// SHA-256, runs the installer, and exits.
// v1.1.9: no volume OSD (slider position only), playlist in its own
// window (state synced through the local server), dragging the video
// moves the window like a title bar (deltas go to the launcher,
// which SetWindowPos'es the Chrome window), same-name sidecar
// subtitles auto-load when subtitles are on (external file beats
// embedded track; dropped bundles matched by file name), and no
// ambiguous standalone "기본" label (the audio box shows the actual
// track). v1.1.8: favicon (new app icon) as data URI.
// v1.1.7: main bar follows the standard player layout (open, play/
// pause, skip, seek/time on the left; rate, audio, one CC button,
// playlist, volume at the right end, fullscreen, settings). All
// subtitle controls live behind that single CC button menu, the
// first text subtitle track is auto-selected when subtitles are on
// (CC on with no track selected showed nothing), and switching
// files clears every subtitle (external file subs included) so the
// previous video's captions never linger.
// v1.1.6: subtitle on/off is a CC toggle button (not a select-list
// item), right-click opens the program menu instead of the browser
// menu, the main bar is compact icon-only buttons with tooltips,
// and the background copy of a dropped file is never shown in the
// UI (it just happens silently; only real buffering shows).
// v1.1.5: frequent playback controls live on the main bar (open
// file, skip, volume, rate, audio/subtitle tracks, playlist,
// fullscreen); only true settings (file association, skip interval,
// Chrome caption settings, shortcut help) live in the settings
// window, styled like a Windows program dialog. Space is the only
// play/pause toggle (clicking the video never pauses), arrow keys
// skip even when a slider/button has focus, and the mouse wheel
// anywhere in the player window adjusts volume (persisted).
// v1.1.3: dropped files play immediately, exactly like files opened
// via the dialog or Explorer (opening method must not change
// behavior). A dropped conversion-needed file is copied to the local
// server in the background while playback already runs from the
// growing temp file; the copy indicator is a small corner pill, not
// a blocking progress box. Temp copies are deleted on replacement
// and on exit; conversion output is streamed, never saved.
// v1.1.2: copy progress wording no longer looks like a download, and
// Matroska files whose CodecIDs Chrome can play skip the copy.
// v1.1.1: drop/open plays immediately, container sniffing for dropped
// files (an .mp4 that is really MPEG-TS must go through the server),
// blob playback error falls back to server conversion, file
// association is an explicit settings toggle (default off), and a
// second launch forwards its file here via server-sent events.
// v1.1.0: server items carry a playback mode (direct/remux/audioconv/
// fullconv). Converted items play from /stream/<i>?t=<sec>&a=<audioIdx>
// (fragmented MP4 from ffmpeg); seeking restarts the stream at that
// position and the page tracks the offset for the time display.
static const char kPlayerHtml[] = R"EPHTML(<!DOCTYPE html>
<html lang="ko">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>EasyPlayer</title>
<link rel="icon" type="image/png" href="data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAACAAAAAgCAYAAABzenr0AAAF9ElEQVR4nKWXe4zUVxXHP/cxs7PL7s7OPnhIbaWtpiGBEjWxNtWSojQpkhrqYmqVqk1TG5PGRzFpmhpNtGk0oqmoiG2ypaHqQKFAmrqGLrQRMNRqH5gIVAShLN3Zme7u7Kw7v9/v3uMfMzu7zCyzQzi/3Pz+OPee77nneY8CIJ02rF/vVol0XXit/yvB34+v8mPj8xFRiCiuhJQSlBKTnJeJL//wgbab7nj2iFJD9PYaduxwqjedNjvWr3fLzxxdO96378niq298KLqQhTC8Itwailnsgi7ityw/27Zh7bfeuv6Tu3rTaaMAVpx97Y6RJ7a9WNg9AFo71RRTqCu7eA2JIEEoRN7Mu3MlyYfvWffm9TfvtqtEuk499shThV0D0JpwKGXES815pUCh8FLLa4iUgkQTKNz4Cwc0HS2//YTIYT14aN+G4uFji8TgAIP3gFQtcJFjsljEGo0q36h23xxLPIgYYtoHR4715A/u/roO3jyx2g0Oi4rHwMus51wU0d7WypJrPkhmOEsURVhrLhsfAbygYjEVXchK8NbJ1drlJ7p9GChRSgm1HwrCKCLV0c7Le7bz+Pe/R0tLM5lsDhCM0bOcmuNT4MNQ+fxEl25Ea4UiDCPaWuex8aEHONS/k2987R7CMOL9kVGM1milS25pyBIy5Vl06Tf3KaUUkXM457j6qsX88ic/ZP+e7Xzu9tsYHRujUChgrUGrRuRR+etScDS2lFIYY/De45zjYyuWsXPbFnZu28KKZUvJDOeYLAZYY0oQc8lEShZoNH6mM2paEe89a1bfxsEX/8hvNv2YRQt7GBrO4rzHGFM/HisuaNAC1aS1RmuNcw5rLfffezeH/7ybxzY+hDWa4eHsdMrOuioxcGU0dVPnHJ2pDn7wyLf5x6sv8c377yWMIlSdqmqZmXKXIMHX5Zc2XcwvBgFBGIDUky/YWZ1cu68u3zmHMQZjDEOZYTZt/h1b+55jZHSMzlQHs5X2KXm2IYRL8L33UA7IYjFga992fv7rpzh95iwdySTdXSmcc3Xkgq3UhTr41XzvSzFsyum2a+9LPP6zzbz+xtu0tc6ju6sL5yKiqA54OQ0uywIiUjE3wJGjr/Ojnz5J/8uvEI/F6OnuxDlHFDX+lrAN4VMqKtZajDG8c+o0T2z6Fb/fuYcwDEklk4gIURg1DDwjBjx+Dg2891hryb0/wpann2Xz1j6y2RwdHUmamxNE7jKAZ2gg+BkWmI10qUzEmuLkRkdZuaaXfx1/h/ZkO109XbjI4UQq++rcoIQxSzmwle5UrYUXfL4AlF5nI6MFst7RmUjgxicIpgTWc50qydYtzaDVxXvLUW1nNYAIKm5J3Xc39gM9EEagFEqpUoNphETAWtxQlpFn9iFBAKrWUnZam7JgpZAwwnQmSX55DaYziUQRxthySZ1LAVXJFozGjxXI7z1IeG4IFdfT+VzuBba6P0/d3mVynN/wKKY7hUSO/Hge53x9s5d5Wmva21pR1uKyI0TnM6i4BfHVZpppgSrzGU3w73PI8TOIeL70hXVcd90SikGIvkRz8SLEYzFOn/kvf0g/DwjKWFSi/N6sxgCsam3JErcixaJcNAsIqEQcEaEpHuM7j25k6ZLFBMwazBUbxoGT54bYOzBAYWICrTXifc1GZa3o1pacTay4YX9sYfftxRP/QTUnLtJUnEcrxWThf6xZe1e5xDouObSIYIwhm8sxPpbHWou4KnCtkGJRYlct0IkbP7LfXvPpzz+Tv+WVhyePnZyvmnEozEyXiAjGGt57b4hz756fc2ASgZg1xOJxpNrnpcNOJgOduPnG3NWf6X3a/kmpzLJTf33AZ0dfGE33G+Ixp6tHMxFi8Rjxpnh99BlK16SrCL4YCMXQtK/7LKkHv/hgv1KDtjedNjuuvWnPshOHek136heFA0cXR4PDSNVw2kC7qEsqZmlasoCWlR8fTN1313ffvuFT6cpwOjUq3yqyMPOXfV+d/Ns/V0Wj+flXPJpX0JWY9tZM4qNLDyy69c6+AaXencL8Pxszo4nz8tfcAAAAAElFTkSuQmCC">
<style>
  * { box-sizing: border-box; margin: 0; padding: 0; }
  html, body { height: 100%; background: #0b0f14; color: #e6edf3;
    font-family: "Malgun Gothic", "Segoe UI", sans-serif; overflow: hidden; }
  #app { display: flex; flex-direction: column; height: 100%; }
  #stage { position: relative; flex: 1; background: #000; min-height: 0; cursor: grab; }
  #stage.winDrag { cursor: grabbing; }
  video { width: 100%; height: 100%; display: block; background: #000; }
  video::cue { background: rgba(0,0,0,.75); color: #fff; font-size: 1.1em; }
  #dropHint { position: absolute; inset: 0; display: flex; flex-direction: column;
    align-items: center; justify-content: center; gap: 14px; text-align: center;
    color: #9fb3c8; pointer-events: none; padding: 20px; }
  #dropHint .big { font-size: 30px; font-weight: 700; color: #e6edf3; }
  #dropHint .sub { font-size: 15px; line-height: 1.7; }
  #stage.dragging { outline: 3px dashed #2dd4bf; outline-offset: -12px; }
  #toast { position: absolute; left: 50%; top: 24px; transform: translateX(-50%);
    background: rgba(13,20,28,.92); border: 1px solid #2b3a4a; color: #e6edf3;
    padding: 10px 18px; border-radius: 8px; font-size: 14px; display: none;
    max-width: 90%; text-align: center; z-index: 30; }
  #loading { position: absolute; inset: 0; display: none; align-items: center;
    justify-content: center; flex-direction: column; gap: 14px; z-index: 25;
    background: rgba(0,0,0,.35); color: #c9d6e2; font-size: 15px; pointer-events: none; }
  #loading.open { display: flex; }
  .spin { width: 44px; height: 44px; border-radius: 50%;
    border: 4px solid #22303f; border-top-color: #2dd4bf;
    animation: sp 0.9s linear infinite; }
  @keyframes sp { to { transform: rotate(360deg); } }
  #bar { background: #111820; border-top: 1px solid #22303f; padding: 3px 8px 5px; }
  /* Fullscreen: the bar becomes an overlay on the video and
     auto-hides; mouse movement brings it back. Windowed mode
     keeps it always visible in the normal layout. */
  body.fs #bar { position: fixed; left: 0; right: 0; bottom: 0;
    z-index: 35; transform: translateY(100%);
    transition: transform .25s ease; }
  body.fs.barShow #bar { transform: translateY(0); }
  body.fs.hideCursor, body.fs.hideCursor * { cursor: none !important; }
  #seekRow { display: flex; align-items: center; gap: 8px; }
  #seek { flex: 1; accent-color: #2dd4bf; height: 16px; cursor: pointer; min-width: 60px; }
  .time { font-size: 12px; color: #9fb3c8; font-variant-numeric: tabular-nums; white-space: nowrap; }
  #btnRow { display: flex; align-items: center; gap: 4px; margin-top: 2px; flex-wrap: wrap; }
  button { background: #1b2836; color: #e6edf3; border: 1px solid #2b3a4a;
    border-radius: 6px; padding: 5px 10px; font-size: 13px; cursor: pointer; }
  button:hover { background: #24364a; }
  button.primary { background: #0e7490; border-color: #155e75; }
  button.primary:hover { background: #0891b2; }
  /* Caption-settings loading state: the settings page can take a
     moment to appear, so the button spins instead of looking dead. */
  .btnSpin { display: inline-block; width: 13px; height: 13px;
    border-radius: 50%; vertical-align: -2px; margin-right: 7px;
    border: 2px solid rgba(128,140,150,.4); border-top-color: #0e7490;
    animation: sp 0.8s linear infinite; }
  button.primary .btnSpin { border-color: rgba(255,255,255,.35);
    border-top-color: #fff; }
  button:disabled { opacity: .75; cursor: default; }
  /* Main bar controls are compact icon-only buttons; the tooltip
     carries the label so the bar stays one slim row. */
  button.iconBtn { width: 32px; height: 28px; padding: 0; font-size: 15px;
    display: inline-flex; align-items: center; justify-content: center; flex: none; }
  button.iconBtn.ccBtn { font-size: 12px; font-weight: 700; letter-spacing: .5px; }
  button.toggleBtn { opacity: .45; }
  button.toggleBtn.on { opacity: 1; background: #0e7490; border-color: #2dd4bf; color: #fff; }
  select { background: #1b2836; color: #e6edf3; border: 1px solid #2b3a4a;
    border-radius: 6px; padding: 2px 2px; font-size: 12.5px; height: 28px; }
  #rate { width: 56px; }
  #audioSel { width: 92px; }
  #vol { width: 84px; accent-color: #2dd4bf; }
  #title { flex: 1; font-size: 12.5px; color: #c9d6e2; overflow: hidden;
    text-overflow: ellipsis; white-space: nowrap; min-width: 40px; }
  #modeBadge { font-size: 11px; color: #5eead4; border: 1px solid #155e75;
    background: #0c2a33; border-radius: 20px; padding: 1px 7px; white-space: nowrap;
    display: none; }
  .volGroup { display: flex; align-items: center; gap: 3px; }
  /* Update notice: hidden unless the launcher found a newer
     version. Teal highlight so it is noticed without a popup. */
  #updateBtn { display: none; background: #0e7490; border-color: #2dd4bf;
    color: #fff; font-weight: 700; }
  #updateBtn.show { display: inline-flex; }
  #updateBtn:hover { background: #0891b2; }
  #guide { position: absolute; inset: 0; background: rgba(4,8,12,.72);
    display: none; align-items: center; justify-content: center; z-index: 40; padding: 20px; }
  #guide.open { display: flex; }
  #guideCard { background: #131d28; border: 1px solid #2b3a4a; border-radius: 14px;
    max-width: 640px; width: 100%; padding: 26px 30px; line-height: 1.75; font-size: 15px;
    max-height: 92%; overflow-y: auto; }
  #guideCard h2 { font-size: 20px; margin-bottom: 12px; color: #5eead4; }
  #guideCard ol { margin: 8px 0 8px 22px; }
  #guideBtns { display: flex; gap: 10px; margin-top: 18px; justify-content: flex-end; }
  label.chk { font-size: 13px; color: #9fb3c8; display: flex; align-items: center; gap: 6px; margin-right: auto; }
  /* Settings window: Windows program dialog look (light gray,
     title bar, group boxes, standard controls), not a web panel. */
  #settingsMenu { position: fixed; inset: 0; background: rgba(4,8,12,.55);
    display: none; align-items: center; justify-content: center; z-index: 45; padding: 18px; }
  #settingsMenu.open { display: flex; }
  #settingsDlg { background: #f0f0f0; color: #000; width: min(460px, 96vw);
    max-height: 96%; overflow-y: auto; border: 1px solid #6d6d6d;
    box-shadow: 0 8px 32px rgba(0,0,0,.55);
    font-family: "Malgun Gothic", "Segoe UI", sans-serif; font-size: 13px; }
  .dlgTitle { display: flex; align-items: center; gap: 8px; background: #f0f0f0;
    padding: 8px 8px 8px 12px; font-size: 13px; color: #000; user-select: none; }
  .dlgTitle .dlgName { flex: 1; }
  .dlgX { background: transparent; border: none; color: #000; width: 42px; height: 28px;
    font-size: 14px; border-radius: 0; padding: 0; cursor: pointer; }
  .dlgX:hover { background: #e81123; color: #fff; }
  .dlgBody { padding: 4px 14px 6px; }
  #settingsDlg fieldset { border: 1px solid #d0d0d0; margin: 10px 0; padding: 10px 12px 12px; }
  #settingsDlg legend { padding: 0 4px; font-size: 13px; color: #000; }
  #settingsDlg label.chkWin { display: flex; align-items: flex-start; gap: 7px;
    font-size: 13px; color: #000; cursor: pointer; line-height: 1.5; }
  #settingsDlg .dlgNote { color: #555; font-size: 12px; line-height: 1.6; margin-top: 6px; }
  #settingsDlg select { background: #fff; color: #000; border: 1px solid #7a7a7a;
    border-radius: 0; padding: 3px 4px; font-size: 13px; font-family: inherit; }
  #settingsDlg .winBtn { background: #e1e1e1; color: #000; border: 1px solid #adadad;
    border-radius: 0; padding: 4px 14px; font-size: 13px; font-family: inherit;
    min-width: 84px; cursor: pointer; }
  #settingsDlg .winBtn:hover { background: #e5f1fb; border-color: #0078d7; }
  #settingsDlg .winBtn.default { border-color: #0078d7; box-shadow: inset 0 0 0 1px #0078d7; }
  .dlgRow { display: flex; align-items: center; gap: 10px; }
  .dlgFoot { display: flex; justify-content: flex-end; gap: 8px; padding: 10px 14px 14px; }
  /* Right-click program menu + CC subtitle menu, Windows menu look
     (never the browser's). */
  #ctxMenu, #ccMenu { position: fixed; z-index: 60; display: none; min-width: 220px;
    background: #f9f9f9; color: #000; border: 1px solid #999;
    box-shadow: 2px 2px 8px rgba(0,0,0,.45); padding: 2px;
    font-family: "Malgun Gothic", "Segoe UI", sans-serif; font-size: 13px;
    user-select: none; }
  #ctxMenu.open, #ccMenu.open { display: block; }
  .ctxItem { position: relative; display: flex; align-items: center;
    padding: 5px 10px 5px 30px; cursor: default; white-space: nowrap; }
  .ctxItem:hover { background: #e5f1fb; outline: 1px solid #cce8ff; }
  .ctxCheck { position: absolute; left: 9px; width: 14px; text-align: center; }
  .ctxLabel { flex: 1; }
  .ctxKey { color: #666; margin-left: 28px; font-size: 12px; }
  .ctxSep { height: 1px; background: #d6d6d6; margin: 3px 2px 3px 28px; }
  .ctxItem.disabled { color: #999; }
  .ctxItem.disabled:hover { background: transparent; outline: none; }
</style>
</head>
<body>
<div id="app">
  <div id="stage">
    <video id="v" playsinline></video>
    <div id="dropHint">
      <div class="big">EasyPlayer</div>
      <div class="sub">영상 파일을 여기에 끌어다 놓거나<br>아래 <b>파일 열기</b> 버튼을 누르세요.<br>
      어떤 포맷이든, 어떤 방식으로 열든 바로 재생되고<br>
      크롬 실시간 자막이 한국어로 자동 번역됩니다.</div>
    </div>
    <div id="toast"></div>
    <div id="loading"><div class="spin"></div><div id="loadingText">불러오는 중…</div></div>
)EPHTML"
R"EPHTML(    <div id="guide">
      <div id="guideCard">
        <h2>자동 번역 자막 처음 설정 (한 번만)</h2>
        <p>EasyPlayer는 크롬의 <b>실시간 자막 + 실시간 번역</b> 기능으로 번역 자막을 띄웁니다.
        처음 한 번만 아래 설정을 켜 주세요. (전용 프로필에 저장되어 다음부터는 자동으로 켜집니다)</p>
        <ol>
          <li>아래 <b>자막 설정 열기</b> 버튼을 누르면 EasyPlayer 전용 크롬 프로필의
              접근성 설정 창이 따로 열립니다.
              (이 플레이어 창에는 주소창이 없고, 평소 쓰는 크롬에서 설정해도
              프로필이 달라서 적용되지 않습니다)</li>
          <li>그 창에서 <b>실시간 자막</b> 켜기</li>
          <li><b>실시간 번역</b> 켜고, 번역 언어를 <b>한국어</b>로 선택</li>
          <li>자막 언어 관리에서 영상 언어(일본어/영어 등) <b>언어 팩 추가</b></li>
        </ol>
        <p>설정 후 영상을 재생하면 화면 아래에 한국어 번역 자막이 뜹니다.
        자막 상자는 마우스로 끌어 위치를 옮길 수 있습니다.</p>
        <p>파일 연결(탐색기에서 EasyPlayer로 열기)은 기본으로 꺼져 있습니다.
        원하면 설정 창의 <b>파일 연결</b> 항목으로 직접 켜세요. 기본 프로그램은 바뀌지 않습니다.</p>
        <p>파일은 어떤 방식으로 열든(끌어다 놓기, 파일 열기 버튼, 탐색기) 바로 재생됩니다.</p>
        <p>AVI·WMV·HEVC·AC3/DTS 등 크롬이 직접 못 여는 파일은 내장 ffmpeg가
        실시간으로 변환해서 재생합니다. 오디오 트랙은 아래쪽 바에서, 자막은 CC 버튼 메뉴에서 바꿀 수 있습니다.
        (이미지 자막 PGS/VobSub은 표시할 수 없습니다)</p>
        <div id="guideBtns">
          <label class="chk"><input type="checkbox" id="guideNever"> 다시 보지 않기</label>
          <button id="guideSettingsBtn" class="primary">자막 설정 열기</button>
          <button id="guideClose">확인</button>
        </div>
      </div>
    </div>
  </div>
  <div id="settingsMenu">
    <div id="settingsDlg" role="dialog" aria-label="설정">
      <div class="dlgTitle"><span>⚙</span><span class="dlgName">설정</span>
        <button id="settingsClose" class="dlgX" title="닫기">✕</button></div>
      <div class="dlgBody">
        <fieldset><legend>파일 연결</legend>
          <label class="chkWin"><input type="checkbox" id="assocChk">
            <span>탐색기에서 영상 파일을 EasyPlayer로 열 수 있게 등록</span></label>
          <div class="dlgNote">기본 꺼짐입니다. 여기서 직접 켤 때만 등록되며,
            기본 프로그램은 바뀌지 않습니다.</div>
        </fieldset>
        <fieldset><legend>재생</legend>
          <div class="dlgRow"><span>스킵 간격</span>
            <select id="skipSel">
              <option value="5">5초</option><option value="10" selected>10초</option>
              <option value="30">30초</option>
            </select></div>
        </fieldset>
        <fieldset><legend>번역 자막 (크롬 실시간 번역)</legend>
          <button id="captionBtn" class="winBtn">크롬 자막(번역) 설정 열기</button>
          <div class="dlgNote">EasyPlayer 전용 크롬 프로필의 접근성 설정 창이 따로 열립니다.
            실시간 자막/실시간 번역 토글과 언어 팩은 거기서 확인하세요.</div>
        </fieldset>
        <fieldset><legend>업데이트</legend>
          <div class="dlgRow"><span>현재 버전</span>
            <b id="curVer">-</b></div>
          <div class="dlgNote" id="updateStatus">최신 버전을 확인하는 중…</div>
          <div class="dlgRow" style="margin-top:8px">
            <button id="updateCheckBtn" class="winBtn">업데이트 확인</button>
            <button id="updateInstallBtn" class="winBtn default"
              style="display:none">지금 업데이트</button>
          </div>
        </fieldset>
        <fieldset><legend>단축키</legend>
          <div class="dlgNote" style="margin-top:0;color:#000">스페이스 재생/일시정지 · ←/→ 스킵 ·
            마우스 휠/↑/↓ 볼륨 · M 음소거 · Enter/F 전체화면 · Esc 설정 닫기<br>
            화면을 눌러도 멈추지 않습니다. 멈추는 건 스페이스바뿐입니다.</div>
        </fieldset>
      </div>
      <div class="dlgFoot">
        <button id="settingsOk" class="winBtn default">확인</button>
        <button id="settingsCancel" class="winBtn">취소</button>
      </div>
    </div>
  </div>
  <div id="bar">
    <div id="seekRow">
      <span class="time" id="cur">0:00</span>
      <input type="range" id="seek" min="0" max="1000" value="0">
      <span class="time" id="dur">0:00</span>
    </div>
    <div id="btnRow">
      <button id="openBtn" class="iconBtn" title="파일 열기">📂</button>
      <button id="playBtn" class="iconBtn primary" title="재생 (스페이스)">▶</button>
      <button id="skipBackBtn" class="iconBtn" title="뒤로 스킵 (←)">⏪</button>
      <button id="skipFwdBtn" class="iconBtn" title="앞으로 스킵 (→)">⏩</button>
      <span id="title"></span>
      <span id="modeBadge"></span>
      <select id="rate" title="재생 속도">
        <option value="0.5">0.5x</option><option value="0.75">0.75x</option>
        <option value="1" selected>1x</option><option value="1.25">1.25x</option>
        <option value="1.5">1.5x</option><option value="2">2x</option>
      </select>
      <select id="audioSel" title="오디오 트랙"></select>
      <button id="subToggleBtn" class="iconBtn ccBtn toggleBtn on" title="자막" aria-pressed="true" aria-haspopup="menu">CC</button>
      <button id="playlistBtn" class="iconBtn" title="재생목록">☰</button>
      <span class="volGroup"><button id="muteBtn" class="iconBtn" title="음소거 (M)">🔊</button>
        <input type="range" id="vol" min="0" max="100" value="100" title="볼륨"></span>
      <button id="fsBtn" class="iconBtn" title="전체화면 (Enter/F)">⛶</button>
      <button id="updateBtn" class="iconBtn" title="새 버전 업데이트">⬆</button>
      <button id="settingsMenuBtn" class="iconBtn" title="설정">⚙</button>
    </div>
  </div>
</div>
<div id="ctxMenu" role="menu">
  <div class="ctxItem" data-act="open"><span class="ctxCheck"></span><span class="ctxLabel">파일 열기</span></div>
  <div class="ctxItem" data-act="play"><span class="ctxCheck"></span><span class="ctxLabel" id="ctxPlayLabel">재생/일시정지</span><span class="ctxKey">Space</span></div>
  <div class="ctxItem" data-act="skipBack"><span class="ctxCheck"></span><span class="ctxLabel" id="ctxSkipBackLabel">뒤로 스킵</span><span class="ctxKey">←</span></div>
  <div class="ctxItem" data-act="skipFwd"><span class="ctxCheck"></span><span class="ctxLabel" id="ctxSkipFwdLabel">앞으로 스킵</span><span class="ctxKey">→</span></div>
  <div class="ctxItem" data-act="sub"><span class="ctxCheck" id="ctxSubCheck">✓</span><span class="ctxLabel">자막</span></div>
  <div class="ctxItem" data-act="fs"><span class="ctxCheck"></span><span class="ctxLabel">전체화면</span><span class="ctxKey">Enter</span></div>
  <div class="ctxSep"></div>
  <div class="ctxItem" data-act="settings"><span class="ctxCheck"></span><span class="ctxLabel">설정</span></div>
</div>
<div id="ccMenu" role="menu"></div>
<input type="file" id="fileInput" accept="video/*,audio/*,.mkv,.avi,.wmv,.ts,.m2ts,.flv,.mpg,.mpeg,.vob,.srt,.vtt,.ass,.ssa,.smi" multiple hidden>
<input type="file" id="subInput" accept=".srt,.vtt,.ass,.ssa,.smi" hidden>
<script>
const v = document.getElementById('v');
const $ = id => document.getElementById(id);
const MODE_LABEL = { direct: '직접 재생', remux: '리먹스',
                     audioconv: '오디오 변환', fullconv: '전체 변환', blob: '직접 재생' };
let playlist = [];   // server item {kind:'server',...} or {kind:'blob',name,src}
let nowIdx = -1;
let offset = 0;          // stream start position for converted items
let curAudio = -1;       // selected audio stream index (server items)
let curSub = null;       // {type:'track',stream} | {type:'file',name,text}
let subOn = localStorage.getItem('epSubOn') !== '0';  // CC toggle, persisted
let subTrackEl = null;
let seeking = false;

function toast(msg, ms) {
  const t = $('toast'); t.textContent = msg; t.style.display = 'block';
  clearTimeout(t._h); t._h = setTimeout(() => t.style.display = 'none', ms || 3500);
}
function loading(on, text) {
  $('loading').classList.toggle('open', !!on);
  if (text) $('loadingText').textContent = text;
}
function fmt(s) {
  if (!isFinite(s) || s < 0) s = 0;
  s = Math.floor(s);
  const h = Math.floor(s / 3600), m = Math.floor(s % 3600 / 60), sec = s % 60;
  const mm = h ? String(m).padStart(2, '0') : String(m);
  return (h ? h + ':' : '') + mm + ':' + String(sec).padStart(2, '0');
}
function curItem() { return playlist[nowIdx] || null; }
function effMode(it) {
  if (!it) return 'direct';
  if (it.kind === 'blob') return 'blob';
  const a = (it.audios || []).find(x => x.index === curAudio);
  const m = a ? a.mode : it.mode;
  // Still being copied in the background: play through the conversion
  // stream (Range serving a growing file would end playback early).
  if (it.uploading && m === 'direct') return 'remux';
  return m;
}
function isStream() {
  const m = effMode(curItem());
  return m !== 'direct' && m !== 'blob';
}
function posNow() { return offset + (v.currentTime || 0); }
function durTotal() {
  const it = curItem();
  if (it && it.duration) return it.duration;
  return isFinite(v.duration) ? v.duration : 0;
}
// The playlist lives in its own window, not a panel in the player.
// This page owns the list (dropped blob items exist only here), so it
// publishes the state to the local server; the playlist window reads
// it, highlights the current item, and asks back over SSE to play a
// clicked position.
let plPublishTimer = null;
function renderList() {
  clearTimeout(plPublishTimer);
  plPublishTimer = setTimeout(() => {
    const items = playlist.map((it, i) => ({
      name: it.name,
      mode: MODE_LABEL[it.kind === 'blob' ? 'blob' : it.mode] || '',
      now: i === nowIdx
    }));
    fetch('playlist-state', {
      method: 'POST', headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ items })
    }).catch(() => {});
  }, 60);
}
function trackLabel(t, kind) {
  // Compact select: short text in the box, full label in the tooltip.
  let s = '#' + t.index;
  if (t.lang) s += ' ' + t.lang;
  s += ' ' + t.codec;
  return s;
}
function trackTitle(t, kind) {
  let s = kind + ' ' + t.index;
  if (t.lang) s += ' · ' + t.lang;
  if (t.title) s += ' · ' + t.title;
  s += ' (' + t.codec + (t.channels ? ' ' + t.channels + 'ch' : '') + ')';
  return s;
}
function renderTrackSelectors(it) {
  const as = $('audioSel');
  as.innerHTML = '';
  const audios = (it && it.kind === 'server' && it.audios) ? it.audios : [];
  if (audios.length) {
    // Always name the actual track. A lone "기본" label told the user
    // nothing about which audio was playing.
    for (const a of audios) {
      const o = document.createElement('option');
      o.value = a.index; o.textContent = trackLabel(a, '오디오');
      o.title = trackTitle(a, '오디오');
      as.appendChild(o);
    }
    as.value = audios.some(a => a.index === curAudio)
      ? curAudio : audios[0].index;
    as.disabled = audios.length < 2;
  } else {
    const o = document.createElement('option');
    o.value = ''; o.textContent = '오디오'; o.title = '오디오 트랙';
    as.appendChild(o);
    as.disabled = true;
  }
  renderCcMenu();
}
// Every subtitle control lives behind the single CC button: on/off
// check, embedded track list, external subtitle file. No separate
// subtitle select/button cluttering the main bar.
function ccItem(act, label, checked, disabled, title) {
  const d = document.createElement('div');
  d.className = 'ctxItem' + (disabled ? ' disabled' : '');
  d.dataset.act = act;
  if (title) d.title = title;
  const c = document.createElement('span');
  c.className = 'ctxCheck'; c.textContent = checked ? '✓' : '';
  const l = document.createElement('span');
  l.className = 'ctxLabel'; l.textContent = label;
  d.appendChild(c); d.appendChild(l);
  return d;
}
function renderCcMenu() {
  const m = $('ccMenu');
  m.innerHTML = '';
  m.appendChild(ccItem('toggle', '자막 켜기', subOn, false, ''));
  const sep1 = document.createElement('div'); sep1.className = 'ctxSep';
  m.appendChild(sep1);
  const it = curItem();
  const subs = (it && it.kind === 'server' && it.subs) ? it.subs : [];
  if (curSub && curSub.type === 'file')
    m.appendChild(ccItem('file-current', '파일 자막: ' + curSub.name,
                         true, false, ''));
  if (it && it.extSub)
    m.appendChild(ccItem('sidecar', '파일 자막: ' + it.extSub.name,
      !!(curSub && curSub.type === 'sidecar'), false,
      '영상과 같은 이름의 자막 파일'));
  for (const t of subs) {
    const label = trackTitle(t, '자막') + (t.text ? '' : ' (이미지 자막, 표시 불가)');
    m.appendChild(ccItem('track:' + t.index, label,
      !!(curSub && curSub.type === 'track' && curSub.stream === t.index),
      !t.text, ''));
  }
  if (!subs.length && !(curSub && curSub.type === 'file') &&
      !(it && it.extSub))
    m.appendChild(ccItem('none', '자막 트랙 없음', false, true, ''));
  const sep2 = document.createElement('div'); sep2.className = 'ctxSep';
  m.appendChild(sep2);
  m.appendChild(ccItem('load-file', '자막 파일 불러오기…', false, false, ''));
}
function closeCcMenu() { $('ccMenu').classList.remove('open'); }
function openCcMenu() {
  renderCcMenu();
  const m = $('ccMenu'), b = $('subToggleBtn').getBoundingClientRect();
  m.classList.add('open');
  const w = m.offsetWidth, h = m.offsetHeight;
  m.style.left = Math.max(0, Math.min(b.right - w, innerWidth - w - 2)) + 'px';
  m.style.top = Math.max(0, b.top - h - 4) + 'px';
}
function firstTextSub(it) {
  return (it && it.kind === 'server' && it.subs)
    ? it.subs.find(t => t.text) : null;
}
// Same-name external subtitle wins over an embedded track: a sidecar
// file next to the video (server item), or a subtitle dropped in the
// same bundle with a matching file name.
function autoSubFor(it) {
  if (!it) return null;
  if (it.extSub) return { type: 'sidecar', name: it.extSub.name };
  if (it.bundleSub) return { type: 'bundle', name: it.bundleSub.name };
  const first = firstTextSub(it);
  return first ? { type: 'track', stream: first.index } : null;
}
)EPHTML"
R"EPHTML(function playAt(i, startAt, autoplay) {
  if (i < 0 || i >= playlist.length) return;
  const it = playlist[i];
  const prevItem = curItem();
  const sameItem = (i === nowIdx);
  nowIdx = i;
  if (!sameItem) {
    curAudio = (it.kind === 'server') ? it.defaultAudio : -1;
    // Switching files clears every subtitle, external file subs
    // included: the previous video's captions must never linger on
    // the next one. An external subtitle applies to its file only.
    curSub = null;
    clearSubEl();
    for (const t of v.textTracks) t.mode = 'disabled';
    // Subtitles on means a subtitle is actually selected: CC on with
    // nothing selected showed nothing at all ("작동도 안 한다").
    // A same-name external subtitle file auto-loads first.
    if (subOn) curSub = autoSubFor(it);
  }
  offset = 0;
  const mode = effMode(it);
  $('modeBadge').textContent = MODE_LABEL[mode] || mode;
  $('modeBadge').style.display = '';
  $('title').textContent = it.name;
  document.title = it.name + ' - EasyPlayer';
  $('dropHint').style.display = 'none';
  if (autoplay) $('guide').classList.remove('open');
  $('dur').textContent = fmt(it.duration || 0);
  renderList();
  renderTrackSelectors(it);
  if (it.kind === 'blob') {
    if (!sameItem || !v.src) v.src = it.src;
    if (startAt) v.currentTime = startAt;
  } else if (mode === 'direct') {
    if (!sameItem || v.dataset.item != String(it.index)) {
      v.src = it.src;
      v.dataset.item = it.index;
    }
    if (startAt) {
      const seekDirect = () => { v.currentTime = startAt; };
      if (v.readyState >= 1) seekDirect();
      else v.addEventListener('loadedmetadata', seekDirect, { once: true });
    }
  } else {
    offset = startAt || 0;
    v.dataset.item = it.index;
    loading(true, mode === 'fullconv' ? '변환해서 재생 준비 중…' : '재생 준비 중…');
    v.src = 'stream/' + it.index + '?t=' + offset.toFixed(3) + '&a=' + curAudio;
  }
  v.playbackRate = parseFloat($('rate').value);
  applySub();
  if (autoplay) v.play().catch(() => {});
  else { v.pause(); }
  updateTimeUi();
  // Replaced by another file: delete the previous dropped file's
  // temp copy now instead of letting copies accumulate until exit.
  if (prevItem && prevItem !== it && prevItem.kind === 'server' &&
      prevItem.temp && !prevItem.released)
    releaseTempItem(prevItem);
}
function releaseTempItem(it) {
  it.released = true;
  if (it._xhr) { try { it._xhr.abort(); } catch (e) {} }
  activeUploads.delete(it);
  fetch('release/' + it.index, { method: 'POST' }).catch(() => {});
  const i = playlist.indexOf(it);
  if (i >= 0) {
    playlist.splice(i, 1);
    if (i < nowIdx) nowIdx--;
    renderList();
  }
}
function seekTo(target) {
  const d = durTotal();
  target = Math.max(0, d ? Math.min(target, Math.max(0, d - 0.5)) : target);
  if (isStream()) {
    playAt(nowIdx, target, !v.paused || v.ended);
  } else {
    v.currentTime = target;
  }
}
function updateTimeUi() {
  const p = posNow(), d = durTotal();
  $('cur').textContent = fmt(p);
  $('dur').textContent = fmt(d);
  if (!seeking && d > 0) $('seek').value = Math.round(p / d * 1000);
}

)EPHTML"
R"EPHTML(// ----- subtitles (external file / embedded text track) -----
function shiftVtt(text, bySec) {
  if (!bySec) return text;
  const toSec = ts => {
    const m = ts.match(/(?:(\d+):)?(\d+):(\d+)\.(\d+)/);
    return (+(m[1] || 0)) * 3600 + (+m[2]) * 60 + (+m[3]) + (+m[4]) / 1000;
  };
  const toTs = s => {
    s = Math.max(0, s);
    const h = Math.floor(s / 3600), m = Math.floor(s % 3600 / 60),
          sec = Math.floor(s % 60), ms = Math.round((s - Math.floor(s)) * 1000);
    return String(h).padStart(2, '0') + ':' + String(m).padStart(2, '0') + ':' +
           String(sec).padStart(2, '0') + '.' + String(ms).padStart(3, '0');
  };
  return text.split(/\n\n+/).filter(block => {
    const m = block.match(/([\d:.]+)\s+-->\s+([\d:.]+)/);
    return !m || toSec(m[2]) - bySec > 0;
  }).map(block => block.replace(/([\d:.]+)(\s+-->\s+)([\d:.]+)/,
    (all, a, arrow, b) => toTs(toSec(a) - bySec) + arrow + toTs(toSec(b) - bySec))
  ).join('\n\n');
}
let subTrackUrl = null;
let applySubSeq = 0;
function clearSubEl() {
  if (subTrackEl) { subTrackEl.remove(); subTrackEl = null; }
  if (subTrackUrl) { URL.revokeObjectURL(subTrackUrl); subTrackUrl = null; }
}
async function applySub() {
  const seq = ++applySubSeq;
  clearSubEl();
  for (const t of v.textTracks) t.mode = 'disabled';
  if (!subOn || !curSub) return;
  const it = curItem();
  let text = null;
  if (curSub.type === 'file') text = curSub.text;
  else if (curSub.type === 'sidecar' && it && it.kind === 'server') {
    try {
      const r = await fetch('ext-subtitle/' + it.index);
      if (!r.ok) throw new Error(r.status);
      text = await r.text();
    } catch (e) { toast('자막 파일을 불러오지 못했습니다'); return; }
  } else if (curSub.type === 'bundle' && it && it.bundleSub) {
    try { text = await subFileToVtt(it.bundleSub); }
    catch (e) { toast('자막 파일을 불러오지 못했습니다'); return; }
  } else if (curSub.type === 'track' && it && it.kind === 'server') {
    try {
      const r = await fetch('subtitle/' + it.index + '/' + curSub.stream);
      if (!r.ok) throw new Error(r.status);
      text = await r.text();
    } catch (e) { toast('내장 자막을 불러오지 못했습니다'); return; }
  }
  // A newer applySub (file switch, toggle, track change) superseded
  // this fetch: never resurrect the previous file's captions.
  if (seq !== applySubSeq || !subOn || !curSub) return;
  if (text == null) return;
  const shifted = shiftVtt(text, offset);
  subTrackUrl = URL.createObjectURL(new Blob([shifted], { type: 'text/vtt' }));
  subTrackEl = document.createElement('track');
  subTrackEl.kind = 'subtitles'; subTrackEl.label = '자막';
  subTrackEl.srclang = 'ko'; subTrackEl.src = subTrackUrl;
  subTrackEl.default = true;
  v.appendChild(subTrackEl);
  const show = () => { if (subTrackEl && subTrackEl.track)
                         subTrackEl.track.mode = 'showing'; };
  subTrackEl.addEventListener('load', show);
  show();
}
async function subFileToVtt(f) {
  if (/\.(ass|ssa|smi)$/i.test(f.name)) {
    // ASS/SMI need real conversion: the local server runs ffmpeg.
    const r = await fetch('convert-subtitle?name=' +
                          encodeURIComponent(f.name),
                          { method: 'POST', body: f });
    if (!r.ok) throw new Error(r.status);
    return await r.text();
  }
  let text;
  const buf = await f.arrayBuffer();
  try { text = new TextDecoder('utf-8', { fatal: true }).decode(buf); }
  catch (e) { text = new TextDecoder('euc-kr').decode(buf); }
  text = text.replace(/^\uFEFF/, '');
  if (/\.srt$/i.test(f.name)) {
    text = 'WEBVTT\n\n' + text.replace(/\r+/g, '')
      .replace(/(\d{2}:\d{2}:\d{2}),(\d{3})/g, '$1.$2');
  }
  return text;
}
async function loadSubFile(f) {
  let text;
  try { text = await subFileToVtt(f); }
  catch (e) { toast('자막 파일을 불러오지 못했습니다'); return; }
  curSub = { type: 'file', name: f.name, text };
  subOn = true;
  localStorage.setItem('epSubOn', '1');
  renderSubToggle();
  renderTrackSelectors(curItem());
  applySub();
  toast('자막 불러옴: ' + f.name);
}
// Subtitle on/off is a toggle button with a visible state, persisted.
function renderSubToggle() {
  const b = $('subToggleBtn');
  b.classList.toggle('on', subOn);
  b.setAttribute('aria-pressed', subOn ? 'true' : 'false');
  b.title = subOn ? '자막 (켜짐)' : '자막 (꺼짐)';
  $('ctxSubCheck').textContent = subOn ? '✓' : '';
  if ($('ccMenu').classList.contains('open')) renderCcMenu();
}
function toggleSubtitles() {
  subOn = !subOn;
  localStorage.setItem('epSubOn', subOn ? '1' : '0');
  if (subOn && !curSub) curSub = autoSubFor(curItem());
  renderSubToggle();
  applySub();
  toast(subOn ? '자막 켬' : '자막 끔', 1500);
}
$('subToggleBtn').onclick = () => {
  if ($('ccMenu').classList.contains('open')) closeCcMenu();
  else openCcMenu();
};
$('ccMenu').addEventListener('click', e => {
  const item = e.target.closest ? e.target.closest('.ctxItem') : null;
  if (!item || item.classList.contains('disabled')) return;
  const act = item.dataset.act;
  closeCcMenu();
  if (act === 'toggle') toggleSubtitles();
  else if (act === 'load-file') $('subInput').click();
  else if (act === 'sidecar') {
    const it = curItem();
    if (it && it.extSub) {
      curSub = { type: 'sidecar', name: it.extSub.name };
      if (!subOn) {
        subOn = true;
        localStorage.setItem('epSubOn', '1');
        renderSubToggle();
      }
      renderCcMenu();
      applySub();
    }
  }
  else if (act && act.startsWith('track:')) {
    curSub = { type: 'track', stream: parseInt(act.slice(6), 10) };
    if (!subOn) {
      subOn = true;
      localStorage.setItem('epSubOn', '1');
      renderSubToggle();
    }
    renderCcMenu();
    applySub();
  }
});
renderSubToggle();
$('audioSel').onchange = e => {
  curAudio = parseInt(e.target.value, 10);
  const p = posNow();
  playAt(nowIdx, p, !v.paused);
};

)EPHTML"
R"EPHTML(// ----- opening files -----
const DIRECT_EXT = /\.(mp4|m4v|webm|mov|mkv|mka|mp3|wav|ogg|oga|ogv|flac|m4a|aac|opus)$/i;
// Dropped conversion-needed file: create the server item first and
// start playback immediately, exactly like a dialog/Explorer open.
// The bytes copy over silently in the background (the browser never
// reveals a dropped file's path, so the local server needs its own
// copy to convert from and to seek). Nothing about the copy is ever
// shown in the UI; only real buffering shows a loading indicator.
const activeUploads = new Set();
function mergeServerItem(item, data) {
  const keep = { kind: item.kind, temp: item.temp, _xhr: item._xhr,
                 file: item.file, released: item.released };
  Object.assign(item, data, keep);
}
function refreshCurrentItem(item) {
  if (curItem() !== item) return;
  if (subOn && !curSub) {
    curSub = autoSubFor(item);
    if (curSub) applySub();
  }
  const mode = effMode(item);
  $('modeBadge').textContent = MODE_LABEL[mode] || mode;
  $('dur').textContent = fmt(item.duration || 0);
  renderTrackSelectors(item);
  renderList();
  updateTimeUi();
}
async function pollUpload(item) {
  while (item.uploading && !item.released) {
    await new Promise(r => setTimeout(r, 1000));
    if (!item.uploading || item.released) break;
    try {
      const r = await fetch('item/' + item.index);
      if (!r.ok) break;
      mergeServerItem(item, (await r.json()).item);
      refreshCurrentItem(item);
    } catch (e) { break; }
  }
}
function sendUploadData(f, item) {
  const xhr = new XMLHttpRequest();
  item._xhr = xhr;
  xhr.open('POST', 'upload-data/' + item.index);
  xhr.onload = () => {
    activeUploads.delete(item);
    item.uploading = false;
    if (xhr.status === 200) {
      try { mergeServerItem(item, JSON.parse(xhr.responseText).item); }
      catch (e) {}
      item.uploading = false;
      refreshCurrentItem(item);
    } else if (!item.released) {
      toast(item.name + ' 파일을 가져오지 못했습니다', 6000);
    }
  };
  xhr.onerror = () => {
    activeUploads.delete(item);
    item.uploading = false;
    if (!item.released) toast(item.name + ' 파일을 가져오지 못했습니다', 6000);
  };
  xhr.send(f);
}
async function startUpload(f) {
  const r = await fetch('upload-begin', {
    method: 'POST',
    headers: { 'Content-Type': 'application/json' },
    body: JSON.stringify({ name: f.name, size: f.size })
  });
  if (!r.ok) throw new Error(r.status);
  const item = (await r.json()).item;
  item.kind = 'server';
  item.temp = true;
  item.uploading = true;
  item.received = 0;
  item.total = f.size;
  activeUploads.add(item);
  sendUploadData(f, item);   // background copy, not awaited
  pollUpload(item);          // duration/tracks/mode as they firm up
  return item;
}
// Extension alone lies: an ".mp4" can really be MPEG-TS (then blob
// playback fails in Chrome). Sniff the container header; only files
// whose header matches a browser-playable container play as blobs,
// everything else goes to the server for probing/conversion.
async function sniffDirect(f) {
  try {
    const buf = new Uint8Array(await f.slice(0, 524288).arrayBuffer());
    const ascii = (o, n) => String.fromCharCode(...buf.slice(o, o + n));
    if (buf[0] === 0x47 && buf[188] === 0x47 && buf[376] === 0x47)
      return false;  // MPEG-TS whatever the extension says
    if (ascii(4, 4) === 'ftyp') return true;              // MP4/MOV/M4V
    if (buf[0] === 0x1a && buf[1] === 0x45 && buf[2] === 0xdf && buf[3] === 0xa3) {
      if (/\.webm$/i.test(f.name)) return true;
      // Matroska: the track CodecIDs are plain ASCII in the header.
      // Play as a blob (no copy) only when every codec found is one
      // Chrome can decode; anything unknown goes to the server so
      // AC3/DTS/HEVC never fail silently (e.g. video with no sound).
      let head = '';
      for (let i = 0; i < buf.length; i += 8192)
        head += String.fromCharCode(...buf.subarray(i, i + 8192));
      const okV = ['V_MPEG4/ISO/AVC', 'V_VP8', 'V_VP9', 'V_AV1'];
      const okA = ['A_AAC', 'A_MPEG/L3', 'A_OPUS', 'A_VORBIS'];
      const bad = ['V_MPEGH', 'V_MPEG4/ISO/SP', 'V_MPEG4/ISO/ASP', 'V_MPEG2',
                   'V_MPEG1', 'V_MS/VFW', 'V_REAL', 'V_QUICKTIME', 'V_PRORES',
                   'A_AC3', 'A_EAC3', 'A_DTS', 'A_TRUEHD', 'A_FLAC', 'A_PCM',
                   'A_MS/ACM', 'A_MPEG/L2', 'A_MPEG/L1'];
      if (bad.some(c => head.includes(c))) return false;
      const hasV = okV.some(c => head.includes(c));
      const hasA = okA.some(c => head.includes(c));
      f._hasSubs = head.includes('S_TEXT/') || head.includes('S_ASS') ||
                   head.includes('S_SSA');
      return hasV || hasA;
    }
    if (ascii(0, 4) === 'OggS' || ascii(0, 4) === 'fLaC' ||
        ascii(0, 3) === 'ID3') return true;
    if (ascii(0, 4) === 'RIFF' && ascii(8, 4) === 'WAVE') return true;
    if (buf[0] === 0xff && (buf[1] & 0xe0) === 0xe0) return true;  // MP3 frame
    return false;
  } catch (e) { return false; }
}
const SUB_EXT = /\.(srt|vtt|ass|ssa|smi)$/i;
function stemOf(name) { return name.replace(/\.[^.]+$/, ''); }
async function addFiles(files) {
  const media = [], subs = [];
  for (const f of files) {
    if (SUB_EXT.test(f.name)) subs.push(f); else media.push(f);
  }
  // Same-name subtitle in the dropped bundle (movie.srt next to
  // movie.mp4, or movie.ko.srt) belongs to that video and auto-loads
  // when subtitles are on, exactly like a sidecar file on disk.
  const subByStem = new Map();
  for (const f of subs) {
    const stem = stemOf(f.name).toLowerCase();
    subByStem.set(stem, f);
    const dot = stem.lastIndexOf('.');
    if (dot > 0) subByStem.set(stem.slice(0, dot), f);  // movie.ko -> movie
  }
  const matchedSubs = new Set();
  // Dropped/opened files play immediately: the first one right away,
  // the rest go to the playlist. Never just queue them silently.
  let started = false;
  for (const f of media) {
    let item = null;
    if (DIRECT_EXT.test(f.name) && await sniffDirect(f)) {
      item = { kind: 'blob', name: f.name, src: URL.createObjectURL(f), file: f };
      if (f._hasSubs)
        toast('내장 자막은 파일 열기 버튼으로 열면 선택할 수 있습니다', 5000);
    } else {
      // Needs probing/conversion: start playback right away and copy
      // in the background. Identical behavior to dialog/Explorer open.
      try {
        item = await startUpload(f);
      } catch (e) {
        toast(f.name + ' 파일을 열지 못했습니다', 6000);
      }
    }
    if (!item) continue;
    const bundleSub = subByStem.get(stemOf(f.name).toLowerCase());
    if (bundleSub) { item.bundleSub = bundleSub; matchedSubs.add(bundleSub); }
    playlist.push(item);
    if (!started) {
      started = true;
      playAt(playlist.length - 1, 0, true);
    } else {
      renderList();
    }
  }
  if (media.length > 1 && started)
    toast('첫 파일을 재생하고, 나머지는 재생목록에 넣었습니다');
  // Unmatched subtitle files apply to whatever is playing now.
  for (const f of subs) if (!matchedSubs.has(f)) loadSubFile(f);
}
async function openViaDialog() {
  try {
    const r = await fetch('open-dialog', { method: 'POST' });
    if (!r.ok) throw new Error(r.status);
    const data = await r.json();
    if (data.cancelled) return;
    const start = playlist.length;
    for (const item of data.items) { item.kind = 'server'; playlist.push(item); }
    renderList();
    if (data.items.length) playAt(start, 0, true);
  } catch (e) {
    $('fileInput').click();  // fallback: browser file picker
  }
}

)EPHTML"
R"EPHTML(// controls. Standard player layout: open, play/pause, skip on the
// left; rate, audio, CC, playlist, volume (right end), fullscreen,
// settings on the right. Clicking the video never pauses; the
// play/pause button and spacebar toggle.
function togglePlay() { if (v.src) (v.paused ? v.play() : v.pause()); }
function renderPlayBtn() {
  const b = $('playBtn');
  b.textContent = v.paused ? '▶' : '⏸';
  b.title = v.paused ? '재생 (스페이스)' : '일시정지 (스페이스)';
}
$('playBtn').onclick = togglePlay;
v.addEventListener('play', renderPlayBtn);
v.addEventListener('pause', renderPlayBtn);
renderPlayBtn();
let skipSec = parseInt(localStorage.getItem('epSkipSec') || '10', 10);
if (![5, 10, 30].includes(skipSec)) skipSec = 10;
function renderSkip() {
  $('skipBackBtn').title = skipSec + '초 뒤로 (←)';
  $('skipFwdBtn').title = skipSec + '초 앞으로 (→)';
  $('skipSel').value = String(skipSec);
}
function seekBy(delta) { if (v.src) seekTo(posNow() + delta); }
$('skipBackBtn').onclick = () => seekBy(-skipSec);
$('skipFwdBtn').onclick = () => seekBy(skipSec);
renderSkip();
renderTrackSelectors(null);
// settings window open/close (Esc and backdrop click close it)
function openSettings() {
  $('assocChk').checked = assocOn;
  $('skipSel').value = String(skipSec);
  $('settingsMenu').classList.add('open');
  showBarTemp();
}
function closeSettings() { $('settingsMenu').classList.remove('open'); }
$('settingsMenuBtn').onclick = openSettings;
$('settingsClose').onclick = closeSettings;
$('settingsCancel').onclick = closeSettings;
$('settingsOk').onclick = async () => {
  skipSec = parseInt($('skipSel').value, 10);
  localStorage.setItem('epSkipSec', String(skipSec));
  renderSkip();
  const wantAssoc = $('assocChk').checked;
  closeSettings();
  if (wantAssoc !== assocOn) {
    try {
      const r = await fetch('file-assoc', {
        method: 'POST', headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ enabled: wantAssoc })
      });
      const d = await r.json();
      assocOn = !!d.consented && !!d.registered;
      toast(wantAssoc ? '파일 연결을 켰습니다. 탐색기에서 영상 파일을 우클릭해 EasyPlayer로 열 수 있습니다.'
                      : '파일 연결을 껐습니다.', 5000);
    } catch (e) { toast('파일 연결 설정을 바꾸지 못했습니다', 6000); }
  }
};
$('settingsMenu').addEventListener('click', e => {
  if (e.target === $('settingsMenu')) closeSettings();
});
// A clicked button keeping focus makes space re-trigger it; drop
// focus after every button click so space always toggles playback.
document.addEventListener('click', e => {
  const b = e.target.closest ? e.target.closest('button') : null;
  if (b) setTimeout(() => b.blur(), 0);
});
v.addEventListener('playing', () => {
  loading(false);
  if (posNow() > lastRestartPos + 5) streamRestarts = 0;
});
v.addEventListener('canplay', () => loading(false));
v.addEventListener('waiting', () => { if (isStream()) loading(true, '버퍼링 중…'); });
let streamRestarts = 0, lastRestartPos = -1, lastRestartAt = 0;
function maybeRestartStream() {
  // Conversion stream ended before the file did (copy frontier caught
  // up, or a seek landed past it): restart at the current position
  // instead of stopping. Guarded so a truly broken file cannot loop.
  const it = curItem();
  if (!it || it.kind !== 'server' || !isStream()) return false;
  const p = posNow();
  const early = it.uploading || (it.duration && p < it.duration - 3);
  if (!early) return false;
  const now = Date.now();
  if (p <= lastRestartPos + 1 && now - lastRestartAt < 10000) streamRestarts++;
  else streamRestarts = 0;
  if (streamRestarts >= 3) return false;
  lastRestartPos = p;
  lastRestartAt = now;
  loading(true, '버퍼링 중…');
  playAt(nowIdx, p, true);
  return true;
}
v.addEventListener('ended', () => {
  loading(false);
  if (maybeRestartStream()) return;
  if (nowIdx + 1 < playlist.length) playAt(nowIdx + 1, 0, true);
});
v.addEventListener('error', async e => {
  if (e.target !== v) return;
  loading(false);
  const it = curItem();
  // Dropped file the browser cannot actually play (wrong container/codec
  // behind a friendly extension): upload it and let the server convert.
  if (it && it.kind === 'blob' && it.file && !it.triedUpload) {
    it.triedUpload = true;
    toast('브라우저가 직접 재생할 수 없는 파일이라 변환해서 재생합니다…');
    try {
      const item = await startUpload(it.file);
      if (it.bundleSub) item.bundleSub = it.bundleSub;
      playlist[nowIdx] = item;
      playAt(nowIdx, 0, true);
      return;
    } catch (err) { /* fall through to the error toast */ }
  }
  if (maybeRestartStream()) return;
  if (v.src && v.error) toast('재생 중 오류가 발생했습니다. 파일이 손상됐거나 지원하지 않는 형식일 수 있습니다.', 6000);
}, true);
v.addEventListener('timeupdate', updateTimeUi);
v.addEventListener('loadedmetadata', () => {
  v.playbackRate = parseFloat($('rate').value);
  updateTimeUi();
});
$('seek').addEventListener('input', e => {
  seeking = true;
  const d = durTotal();
  if (d) $('cur').textContent = fmt(e.target.value / 1000 * d);
});
$('seek').addEventListener('change', e => {
  seeking = false;
  e.target.blur();
  const d = durTotal();
  if (d) seekTo(e.target.value / 1000 * d);
});
$('openBtn').onclick = openViaDialog;
$('playlistBtn').onclick = () => {
  renderList();  // publish freshest state before the window reads it
  fetch('open-playlist', { method: 'POST' })
    .then(r => { if (!r.ok) throw new Error(r.status); })
    .catch(() => toast('재생목록 창을 열지 못했습니다'));
};
$('fileInput').onchange = e => { addFiles([...e.target.files]); e.target.value = ''; };
$('subInput').onchange = e => { if (e.target.files[0]) loadSubFile(e.target.files[0]); e.target.value = ''; };
$('rate').onchange = e => v.playbackRate = parseFloat(e.target.value);
function renderVolume() {
  $('vol').value = Math.round(v.volume * 100);
  $('muteBtn').textContent = (v.muted || v.volume === 0) ? '🔇' : '🔊';
}
// No volume OSD on the video: the slider position is the display.
function setVolume(x) {
  v.volume = Math.max(0, Math.min(1, x));
  v.muted = v.volume === 0;
  localStorage.setItem('epVolume', String(v.volume));
  localStorage.setItem('epMuted', v.muted ? '1' : '0');
  renderVolume();
}
function toggleMute() {
  v.muted = !v.muted;
  localStorage.setItem('epMuted', v.muted ? '1' : '0');
  renderVolume();
}
$('vol').oninput = e => setVolume(e.target.value / 100);
$('muteBtn').onclick = toggleMute;
{ // restore persisted volume
  const saved = parseFloat(localStorage.getItem('epVolume'));
  if (isFinite(saved)) v.volume = Math.max(0, Math.min(1, saved));
  v.muted = localStorage.getItem('epMuted') === '1';
  renderVolume();
}
// Mouse wheel anywhere in the player window adjusts volume (never
// scrolls the page). v1.1.4 listened only on #stage/#bar and bailed
// out while the guide/settings overlay was open, so with the
// first-run guide covering the stage the wheel silently did
// nothing. Now a window capture listener handles every target
// except the settings dialog's own controls and the guide card
// (which scrolls), and never disturbs a seek-bar drag.
function onWheelVolume(e) {
  if (!e.deltaY || seeking) return;
  const t = e.target;
  if (t && t.closest && (t.closest('#settingsDlg') || t.closest('#guideCard')))
    return;
  e.preventDefault();
  e.stopPropagation();
  const notches = e.deltaMode === 1 ? Math.abs(e.deltaY)
                : e.deltaMode === 2 ? Math.abs(e.deltaY) * 10
                : Math.abs(e.deltaY) / 100;
  const delta = (e.deltaY < 0 ? 1 : -1) * 0.1 *
                Math.max(1, Math.min(4, notches));
  setVolume((v.muted ? 0 : v.volume) + delta);
}
window.addEventListener('wheel', onWheelVolume,
                        { passive: false, capture: true });
$('fsBtn').onclick = toggleFs;
// Fullscreen is borderless window resizing by the launcher, NOT
// the Fullscreen API: Chrome always shows its "press Esc to exit"
// bubble for API fullscreen and for F11/browser fullscreen alike,
// with no way to hide it. In borderless mode Chrome is in a normal
// window state (viewport exactly fills the monitor, title bar
// off-screen), so no bubble appears. The API remains only as a
// fallback if the launcher cannot find the player window.
let fsActive = false, fsBusy = false;
// Fullscreen control-bar auto-hide: the bar overlays the video,
// mouse movement shows it, 2.5s without movement hides it (and
// the cursor). It stays while paused, while settings/guide/a
// menu is open, while the mouse is on the bar, or while seeking.
let barTimer = null, mouseOnBar = false;
function barPinned() {
  return !fsActive || v.paused || !v.src || seeking || mouseOnBar ||
    $('settingsMenu').classList.contains('open') ||
    $('guide').classList.contains('open') ||
    $('ctxMenu').classList.contains('open') ||
    $('ccMenu').classList.contains('open');
}
function scheduleBarHide() {
  clearTimeout(barTimer);
  if (!fsActive) return;
  barTimer = setTimeout(() => {
    if (barPinned()) { scheduleBarHide(); return; }
    document.body.classList.remove('barShow');
    document.body.classList.add('hideCursor');
  }, 2500);
}
function showBarTemp() {
  document.body.classList.add('barShow');
  document.body.classList.remove('hideCursor');
  scheduleBarHide();
}
function setFsActive(on) {
  fsActive = !!on;
  document.body.classList.toggle('fs', fsActive);
  if (fsActive) showBarTemp();
  else {
    clearTimeout(barTimer);
    document.body.classList.remove('barShow', 'hideCursor');
  }
}
window.addEventListener('mousemove', () => { if (fsActive) showBarTemp(); });
window.addEventListener('pointerdown', () => { if (fsActive) showBarTemp(); }, true);
$('bar').addEventListener('mouseenter', () => { mouseOnBar = true; showBarTemp(); });
$('bar').addEventListener('mouseleave', () => { mouseOnBar = false; scheduleBarHide(); });
v.addEventListener('pause', showBarTemp);
v.addEventListener('play', scheduleBarHide);
async function toggleFs() {
  if (document.fullscreenElement) {  // API fallback was used
    setFsActive(false);
    document.exitFullscreen().catch(() => {});
    return;
  }
  if (fsBusy) return;
  fsBusy = true;
  try {
    const r = await fetch('toggle-fullscreen', {
      method: 'POST', headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ iw: innerWidth, ih: innerHeight,
        ow: outerWidth, oh: outerHeight, dpr: devicePixelRatio || 1 })
    });
    const j = await r.json();
    if (!j || !j.ok) throw new Error('toggle failed');
    setFsActive(!!j.fullscreen);
  } catch (e) {
    if (!fsActive) $('stage').requestFullscreen().catch(() => {});
  } finally { fsBusy = false; }
}
// After a page reload the launcher may still be in borderless
// fullscreen; resync so Esc/drag behave correctly.
fetch('fullscreen-state').then(r => r.json())
  .then(j => { if (j && j.ok) setFsActive(!!j.fullscreen); })
  .catch(() => {});
document.addEventListener('fullscreenchange', () => {
  if (document.fullscreenElement) setFsActive(true);
  else if (!fsBusy) setFsActive(false);
});
// Clicking the video never pauses. Spacebar is the only toggle.
v.addEventListener('dblclick', toggleFs);

// Dragging the video moves the window, like grabbing the title bar.
// window.moveTo does nothing in a Chrome --app window, so drag deltas
// go to the local launcher, which SetWindowPos'es the Chrome window.
// A plain click (no drag) does nothing, as before.
{
  const stageEl = $('stage');
  let drag = null;        // {id, lastX, lastY, moved}
  let pendDx = 0, pendDy = 0, sending = false;
  const flushMove = () => {
    if (sending || (!pendDx && !pendDy)) return;
    const dx = pendDx, dy = pendDy;
    pendDx = 0; pendDy = 0;
    sending = true;
    fetch('move-window', {
      method: 'POST', headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ dx, dy })
    }).catch(() => {}).finally(() => { sending = false; flushMove(); });
  };
  stageEl.addEventListener('pointerdown', e => {
    if (e.button !== 0 || fsActive) return;
    const t = e.target;
    if (t.closest && t.closest(
        '#guide, #settingsMenu, #ctxMenu, #ccMenu, button, select, input, a'))
      return;
    drag = { id: e.pointerId, startX: e.screenX, startY: e.screenY,
             lastX: e.screenX, lastY: e.screenY, moved: false };
    try { stageEl.setPointerCapture(e.pointerId); } catch (err) {}
  });
  stageEl.addEventListener('pointermove', e => {
    if (!drag || e.pointerId !== drag.id) return;
    const dx = e.screenX - drag.lastX, dy = e.screenY - drag.lastY;
    if (!drag.moved && Math.abs(e.screenX - drag.startX) +
        Math.abs(e.screenY - drag.startY) < 4) return;
    if (dx || dy) {
      drag.moved = true;
      drag.lastX = e.screenX; drag.lastY = e.screenY;
      pendDx += dx; pendDy += dy;
      stageEl.classList.add('winDrag');
      e.preventDefault();
      flushMove();
    }
  });
  const endDrag = e => {
    if (!drag || e.pointerId !== drag.id) return;
    drag = null;
    stageEl.classList.remove('winDrag');
    flushMove();
  };
  stageEl.addEventListener('pointerup', endDrag);
  stageEl.addEventListener('pointercancel', endDrag);
}

// drag & drop
const stage = $('stage');
['dragenter', 'dragover'].forEach(ev => stage.addEventListener(ev, e => {
  e.preventDefault(); stage.classList.add('dragging');
}));
)EPHTML"
R"EPHTML(['dragleave', 'drop'].forEach(ev => stage.addEventListener(ev, e => {
  e.preventDefault(); stage.classList.remove('dragging');
}));
stage.addEventListener('drop', e => addFiles([...e.dataTransfer.files]));

// keyboard. The old handler bailed out whenever focus sat on an
// INPUT/SELECT, so after touching the seek or volume slider the
// arrow keys silently stopped skipping. Now only real typing
// targets are ignored; sliders/buttons never trap the shortcuts.
document.addEventListener('keydown', e => {
  const t = e.target;
  const typing = t && (t.tagName === 'TEXTAREA' || t.isContentEditable ||
    (t.tagName === 'INPUT' && /^(text|search|password|email|url|tel|number)$/.test(t.type)));
  if (typing) return;
  const k = e.key.toLowerCase();
  const menuOpen = $('settingsMenu').classList.contains('open') ||
                   $('guide').classList.contains('open');
  if (k === 'f11') { e.preventDefault(); if (!e.repeat) toggleFs(); return; }
  if (k === 'escape') {
    const anyOpen = menuOpen || $('ctxMenu').classList.contains('open') ||
                    $('ccMenu').classList.contains('open');
    closeCtxMenu(); closeCcMenu(); closeSettings();
    $('guide').classList.remove('open');
    if (!anyOpen && fsActive) toggleFs();
    return;
  }
  // Inside the settings menu, let focused controls behave natively
  // (arrows change the select/slider, space presses the button).
  if (menuOpen && t && (t.tagName === 'SELECT' || t.tagName === 'INPUT' ||
                        t.tagName === 'BUTTON')) return;
  if (k === 'enter') {
    // Enter toggles fullscreen on the player surface. It must not
    // fight native Enter behavior: inside settings/guide, with a
    // menu open, or on a focused button/select (Enter activates /
    // opens it) the native action wins. Sliders keep the shortcut,
    // like the arrow keys. Key repeat must not strobe fullscreen.
    if (e.ctrlKey || e.metaKey || e.altKey) return;
    if (menuOpen || $('ctxMenu').classList.contains('open') ||
        $('ccMenu').classList.contains('open')) return;
    if (t && (t.tagName === 'BUTTON' || t.tagName === 'SELECT' ||
              t.tagName === 'A')) return;
    e.preventDefault();
    if (!e.repeat) toggleFs();
  }
  else if (k === ' ' || k === 'k') { e.preventDefault(); togglePlay(); }
  else if (k === 'arrowright') { e.preventDefault(); seekBy(skipSec); }
  else if (k === 'arrowleft') { e.preventDefault(); seekBy(-skipSec); }
  else if (k === 'arrowup') { e.preventDefault(); setVolume((v.muted ? 0 : v.volume) + 0.1); }
  else if (k === 'arrowdown') { e.preventDefault(); setVolume((v.muted ? 0 : v.volume) - 0.1); }
  else if (k === 'f') toggleFs();
  else if (k === 'm') toggleMute();
}, true);

// Right-click opens the program menu, never the browser menu,
// anywhere in the player window.
function closeCtxMenu() { $('ctxMenu').classList.remove('open'); }
function openCtxMenu(x, y) {
  $('ctxPlayLabel').textContent = v.paused ? '재생' : '일시정지';
  $('ctxSkipBackLabel').textContent = skipSec + '초 뒤로';
  $('ctxSkipFwdLabel').textContent = skipSec + '초 앞으로';
  $('ctxSubCheck').textContent = subOn ? '✓' : '';
  const m = $('ctxMenu');
  m.classList.add('open');
  showBarTemp();
  const w = m.offsetWidth, h = m.offsetHeight;
  m.style.left = Math.max(0, Math.min(x, innerWidth - w - 2)) + 'px';
  m.style.top = Math.max(0, Math.min(y, innerHeight - h - 2)) + 'px';
}
window.addEventListener('contextmenu', e => {
  const t = e.target;
  if (t && (t.tagName === 'TEXTAREA' || t.isContentEditable ||
      (t.tagName === 'INPUT' && /^(text|search|password|email|url|tel|number)$/.test(t.type))))
    return;  // real typing targets keep their native menu
  e.preventDefault();
  openCtxMenu(e.clientX, e.clientY);
}, true);
document.addEventListener('pointerdown', e => {
  if (!e.target.closest || !e.target.closest('#ctxMenu')) closeCtxMenu();
  if (!e.target.closest ||
      (!e.target.closest('#ccMenu') && !e.target.closest('#subToggleBtn')))
    closeCcMenu();
}, true);
window.addEventListener('resize', () => { closeCtxMenu(); closeCcMenu(); });
window.addEventListener('blur', () => { closeCtxMenu(); closeCcMenu(); });
$('ctxMenu').addEventListener('click', e => {
  const item = e.target.closest ? e.target.closest('.ctxItem') : null;
  if (!item) return;
  closeCtxMenu();
  const act = item.dataset.act;
  if (act === 'open') openViaDialog();
  else if (act === 'play') togglePlay();
  else if (act === 'skipBack') seekBy(-skipSec);
  else if (act === 'skipFwd') seekBy(skipSec);
  else if (act === 'sub') toggleSubtitles();
  else if (act === 'fs') toggleFs();
  else if (act === 'settings') openSettings();
});

// ----- update notice (v1.1.11) -----
// The launcher checks versions.json (startup + every 30 min) and
// owns download/hash/install; this page only renders the state.
// A newer version lights the main-bar update button; no popup
// interrupts playback. Installing starts only from the settings
// window's update section.
let updateState = null, updatePoll = null, updateErrShown = '';
function renderUpdate(d) {
  updateState = d;
  $('curVer').textContent = 'v' + d.current;
  const btn = $('updateBtn'), st = $('updateStatus'),
        inst = $('updateInstallBtn'), chk = $('updateCheckBtn');
  const showBtn = d.available || d.state === 'downloading' ||
                  d.state === 'installing';
  btn.classList.toggle('show', !!showBtn);
  btn.title = d.latest ? ('새 버전 v' + d.latest + ' 업데이트') : '새 버전 업데이트';
  inst.style.display = d.state === 'available' ? '' : 'none';
  if (d.state === 'available')
    inst.textContent = 'v' + d.latest + '로 업데이트';
  chk.disabled = !!d.busy;
  inst.disabled = !!d.busy;
  if (d.state === 'checking') st.textContent = '최신 버전을 확인하는 중…';
  else if (d.state === 'available')
    st.textContent = '새 버전 v' + d.latest + '이(가) 있습니다. 업데이트하면 설치 파일을 내려받아 확인한 뒤 설치가 시작되고 플레이어는 종료됩니다.';
  else if (d.state === 'downloading')
    st.textContent = '업데이트 파일 다운로드 중… ' + d.percent + '%';
  else if (d.state === 'installing') {
    st.textContent = '설치 프로그램을 실행했습니다. 플레이어가 종료됩니다.';
    toast('업데이트 설치를 시작합니다. 플레이어가 종료됩니다.', 6000);
    setTimeout(() => { try { window.close(); } catch (e) {} }, 1500);
  }
  else if (d.state === 'uptodate')
    st.textContent = '최신 버전입니다.';
  else if (d.state === 'error') {
    st.textContent = d.error || '업데이트 확인에 실패했습니다.';
    // Toast only for a failed install attempt, once; a failed
    // background check stays silent (settings text is enough).
    if (d.error && d.error !== updateErrShown &&
        (d.error.includes('다운로드') || d.error.includes('검증') ||
         d.error.includes('실행'))) {
      updateErrShown = d.error;
      toast(d.error, 7000);
    }
  }
  else st.textContent = '업데이트 확인을 눌러 최신 버전을 확인할 수 있습니다.';
  const busy = d.state === 'checking' || d.state === 'downloading';
  if (busy && !updatePoll)
    updatePoll = setInterval(refreshUpdate, 700);
  if (!busy && updatePoll) { clearInterval(updatePoll); updatePoll = null; }
}
async function refreshUpdate() {
  try {
    const r = await fetch('update-status');
    renderUpdate(await r.json());
  } catch (e) { /* launcher gone or busy: keep last state */ }
}
$('updateBtn').onclick = () => { openSettings(); refreshUpdate(); };
$('updateCheckBtn').onclick = async () => {
  updateErrShown = '';
  try {
    const r = await fetch('update-check', { method: 'POST' });
    renderUpdate(await r.json());
  } catch (e) { toast('업데이트 확인을 시작하지 못했습니다', 6000); }
};
$('updateInstallBtn').onclick = async () => {
  updateErrShown = '';
  try {
    const r = await fetch('update-install', { method: 'POST' });
    renderUpdate(await r.json());
  } catch (e) { toast('업데이트를 시작하지 못했습니다', 6000); }
};
refreshUpdate();
setInterval(refreshUpdate, 5 * 60 * 1000);

// caption settings (dedicated profile; this --app window has no address bar)
// Opening takes a moment (Chrome has to create the settings page),
// so both buttons immediately switch to a loading spinner until
// the launcher confirms, instead of looking like nothing happened.
let captionOpening = false;
function openCaptionSettings() {
  if (captionOpening) return;
  captionOpening = true;
  const btns = [$('captionBtn'), $('guideSettingsBtn')].filter(Boolean);
  const saved = btns.map(b => b.innerHTML);
  btns.forEach(b => {
    b.disabled = true;
    b.innerHTML = '<span class="btnSpin"></span>자막 설정 여는 중…';
  });
  const done = () => {
    captionOpening = false;
    btns.forEach((b, i) => { b.disabled = false; b.innerHTML = saved[i]; });
  };
  fetch('open-caption-settings', { method: 'POST' })
    .then(r => {
      if (!r.ok) throw new Error(r.status);
      done();
      toast('자막 설정 창을 열었습니다. 실시간 자막/실시간 번역 토글과 언어 팩을 확인하세요.', 6000);
    })
    .catch(() => {
      done();
      toast('자막 설정 창을 열지 못했습니다. 크롬이 설치되어 있는지 확인하세요.', 6000);
    });
}
$('captionBtn').onclick = openCaptionSettings;
$('guideSettingsBtn').onclick = openCaptionSettings;

// guide overlay
function showGuide() { $('guide').classList.add('open'); }
$('guideClose').onclick = () => {
  $('guide').classList.remove('open');
  if ($('guideNever').checked) localStorage.setItem('epGuideSeen', '1');
};
if (!localStorage.getItem('epGuideSeen')) showGuide();

// file association setting (explicit user opt-in, default off).
// The settings dialog checkbox + OK button is the consent; nothing
// registers at install or first run.
let assocOn = false;
async function refreshAssoc() {
  try {
    const r = await fetch('file-assoc');
    const d = await r.json();
    assocOn = !!d.consented && !!d.registered;
  } catch (e) { assocOn = false; }
}
refreshAssoc();

// server playlist (files passed on command line) + heartbeat
fetch('playlist.json').then(r => r.json()).then(items => {
  if (items && items.length) {
    for (const it of items) it.kind = 'server';
    playlist = items.concat(playlist);
    renderList();
    let startPos = 0;
    const m = location.hash.match(/play=(\d+)/);
    if (m) {
      const pos = playlist.findIndex(it => it.kind === 'server' &&
                                          it.index === parseInt(m[1], 10));
      if (pos >= 0) startPos = pos;
    }
    playAt(startPos, 0, true);
  }
}).catch(() => {});
// A second launch forwards its file to this running player: play it now.
try {
  const es = new EventSource('events');
  es.onmessage = async e => {
    let d = null;
    try { d = JSON.parse(e.data); } catch (err) { return; }
    if (!d) return;
    if (d.type === 'update') { refreshUpdate(); return; }
    if (d.type === 'play-pos') {
      // Clicked in the separate playlist window.
      if (d.pos >= 0 && d.pos < playlist.length) playAt(d.pos, 0, true);
      return;
    }
    if (d.type !== 'play') return;
    try {
      const items = await (await fetch('playlist.json')).json();
      for (const it of items) {
        it.kind = 'server';
        if (!playlist.some(p => p.kind === 'server' && p.index === it.index))
          playlist.push(it);
      }
      const pos = playlist.findIndex(p => p.kind === 'server' && p.index === d.index);
      if (pos >= 0) playAt(pos, 0, true);
    } catch (err) { /* heartbeat/next open will recover */ }
  };
} catch (e) { /* old server without events */ }
setInterval(() => fetch('heartbeat').catch(() => {}), 5000);
fetch('heartbeat').catch(() => {});
window.addEventListener('pagehide', () => navigator.sendBeacon('bye'));
</script>
</body>
</html>
)EPHTML";

// Playlist window page (separate Chrome --app window). The main
// player page owns the list and publishes it to the local server;
// this window renders that state, highlights the current item, and
// asks the main page (via server SSE) to play a clicked position.
static const char kPlaylistHtml[] = R"EPHTML(<!DOCTYPE html>
<html lang="ko">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>재생목록 - EasyPlayer</title>
<style>
  * { box-sizing: border-box; margin: 0; padding: 0; }
  html, body { height: 100%; background: #0e151e; color: #e6edf3;
    font-family: "Malgun Gothic", "Segoe UI", sans-serif; }
  #head { padding: 8px 10px; font-size: 13px; font-weight: 700;
    color: #5eead4; border-bottom: 1px solid #22303f;
    display: flex; align-items: center; gap: 8px; }
  #count { color: #7d93a8; font-size: 12px; font-weight: 400; }
  #list { overflow-y: auto; height: calc(100% - 37px); }
  .plItem { padding: 7px 10px; font-size: 13px; cursor: pointer;
    color: #c9d6e2; overflow: hidden; text-overflow: ellipsis;
    white-space: nowrap; border-bottom: 1px solid #16222f; }
  .plItem:hover { background: #16222f; }
  .plItem.now { background: #12303a; color: #5eead4; }
  .plItem .m { color: #7d93a8; font-size: 12px; margin-left: 8px; }
  #empty { padding: 28px 18px; color: #7d93a8; font-size: 14px;
    text-align: center; line-height: 1.7; }
</style>
</head>
<body>
<div id="head">재생목록 <span id="count"></span></div>
<div id="list"></div>
<script>
const listEl = document.getElementById('list');
async function refresh() {
  try {
    const d = await (await fetch('playlist-state')).json();
    const items = d.items || [];
    document.getElementById('count').textContent =
      items.length ? items.length + '개' : '';
    listEl.innerHTML = '';
    if (!items.length) {
      const e = document.createElement('div');
      e.id = 'empty';
      e.textContent = '재생목록이 비어 있습니다.';
      listEl.appendChild(e);
      return;
    }
    items.forEach((it, i) => {
      const div = document.createElement('div');
      div.className = 'plItem' + (it.now ? ' now' : '');
      div.textContent = (it.now ? '▶ ' : '') + (i + 1) + '. ' + it.name;
      div.title = it.name;
      if (it.mode) {
        const m = document.createElement('span');
        m.className = 'm'; m.textContent = it.mode;
        div.appendChild(m);
      }
      div.onclick = () => fetch('playlist-play', {
        method: 'POST', headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ pos: i })
      }).catch(() => {});
      listEl.appendChild(div);
    });
    const now = listEl.querySelector('.plItem.now');
    if (now) now.scrollIntoView({ block: 'nearest' });
  } catch (e) { /* main player gone; keep last list */ }
}
refresh();
try {
  const es = new EventSource('events');
  es.onmessage = e => {
    try {
      const d = JSON.parse(e.data);
      if (d && (d.type === 'playlist' || d.type === 'play' ||
                d.type === 'play-pos')) refresh();
    } catch (err) {}
  };
} catch (e) {}
setInterval(refresh, 3000);
</script>
</body>
</html>
)EPHTML";
