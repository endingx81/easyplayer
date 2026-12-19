#pragma once
// EasyPlayer player page (embedded). UTF-8.
static const char kPlayerHtml[] = R"EPHTML(<!DOCTYPE html>
<html lang="ko">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>EasyPlayer</title>
<style>
  * { box-sizing: border-box; margin: 0; padding: 0; }
  html, body { height: 100%; background: #0b0f14; color: #e6edf3;
    font-family: "Malgun Gothic", "Segoe UI", sans-serif; overflow: hidden; }
  #app { display: flex; flex-direction: column; height: 100%; }
  #stage { position: relative; flex: 1; background: #000; min-height: 0; }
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
  #bar { background: #111820; border-top: 1px solid #22303f; padding: 8px 14px 12px; }
  #seekRow { display: flex; align-items: center; gap: 10px; }
  #seek { flex: 1; accent-color: #2dd4bf; height: 22px; cursor: pointer; }
  .time { font-size: 13px; color: #9fb3c8; font-variant-numeric: tabular-nums; white-space: nowrap; }
  #btnRow { display: flex; align-items: center; gap: 8px; margin-top: 4px; flex-wrap: wrap; }
  button { background: #1b2836; color: #e6edf3; border: 1px solid #2b3a4a;
    border-radius: 7px; padding: 7px 13px; font-size: 14px; cursor: pointer; }
  button:hover { background: #24364a; }
  button.primary { background: #0e7490; border-color: #155e75; }
  button.primary:hover { background: #0891b2; }
  select { background: #1b2836; color: #e6edf3; border: 1px solid #2b3a4a;
    border-radius: 7px; padding: 7px 6px; font-size: 14px; }
  #vol { width: 90px; accent-color: #2dd4bf; }
  #title { flex: 1; font-size: 14px; color: #c9d6e2; overflow: hidden;
    text-overflow: ellipsis; white-space: nowrap; min-width: 80px; }
  #playlist { display: none; max-height: 180px; overflow-y: auto;
    background: #0e151e; border-top: 1px solid #22303f; }
  #playlist.open { display: block; }
  .plItem { padding: 9px 16px; font-size: 14px; cursor: pointer; color: #c9d6e2;
    overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }
  .plItem:hover { background: #16222f; }
  .plItem.now { background: #12303a; color: #5eead4; }
  #guide { position: absolute; inset: 0; background: rgba(4,8,12,.72);
    display: none; align-items: center; justify-content: center; z-index: 40; padding: 20px; }
  #guide.open { display: flex; }
  #guideCard { background: #131d28; border: 1px solid #2b3a4a; border-radius: 14px;
    max-width: 640px; width: 100%; padding: 26px 30px; line-height: 1.75; font-size: 15px; }
  #guideCard h2 { font-size: 20px; margin-bottom: 12px; color: #5eead4; }
  #guideCard ol { margin: 8px 0 8px 22px; }
  #guideCard .warn { color: #fbbf24; }
  #guideBtns { display: flex; gap: 10px; margin-top: 18px; justify-content: flex-end; }
  label.chk { font-size: 13px; color: #9fb3c8; display: flex; align-items: center; gap: 6px; margin-right: auto; }
</style>
</head>
<body>
<div id="app">
  <div id="stage">
    <video id="v" playsinline></video>
    <div id="dropHint">
      <div class="big">EasyPlayer</div>
      <div class="sub">영상 파일을 여기에 끌어다 놓거나<br>아래 <b>파일 열기</b> 버튼을 누르세요.<br>
      재생하면 크롬 실시간 자막이 한국어로 자동 번역됩니다.</div>
    </div>
    <div id="toast"></div>
    <div id="guide">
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
        <p class="warn">주의: AC3/DTS 오디오나 AVI 파일은 크롬이 재생하지 못해 소리가 안 나거나 재생이 안 될 수 있습니다.
        MP4/MKV(H.264+AAC) 파일이 가장 잘 됩니다.</p>
        <div id="guideBtns">
          <label class="chk"><input type="checkbox" id="guideNever"> 다시 보지 않기</label>
          <button id="guideSettingsBtn" class="primary">자막 설정 열기</button>
          <button id="guideClose">확인</button>
        </div>
      </div>
    </div>
  </div>
  <div id="playlist"></div>
  <div id="bar">
    <div id="seekRow">
      <span class="time" id="cur">0:00</span>
      <input type="range" id="seek" min="0" max="1000" value="0">
      <span class="time" id="dur">0:00</span>
    </div>
    <div id="btnRow">
      <button id="playBtn" class="primary">▶ 재생</button>
      <button id="prevBtn">⏮ 이전</button>
      <button id="nextBtn">⏭ 다음</button>
      <button id="openBtn">📂 파일 열기</button>
      <button id="subBtn">자막 파일</button>
      <button id="listBtn">재생목록</button>
      <button id="guideBtn">번역 설정 안내</button>
      <button id="settingsBtn">자막 설정 열기</button>
      <span id="title"></span>
      <select id="rate">
        <option value="0.5">0.5x</option><option value="0.75">0.75x</option>
        <option value="1" selected>1x</option><option value="1.25">1.25x</option>
        <option value="1.5">1.5x</option><option value="2">2x</option>
      </select>
      <button id="muteBtn">🔊</button>
      <input type="range" id="vol" min="0" max="100" value="100">
      <button id="fsBtn">⛶ 전체화면</button>
    </div>
  </div>
</div>
<input type="file" id="fileInput" accept="video/*,audio/*,.mkv,.srt,.vtt" multiple hidden>
<input type="file" id="subInput" accept=".srt,.vtt" hidden>
<script>
const v = document.getElementById('v');
const $ = id => document.getElementById(id);
let playlist = [];   // {name, src}
let nowIdx = -1;
let subTrackEl = null;

function toast(msg, ms) {
  const t = $('toast'); t.textContent = msg; t.style.display = 'block';
  clearTimeout(t._h); t._h = setTimeout(() => t.style.display = 'none', ms || 3500);
}
function fmt(s) {
  if (!isFinite(s) || s < 0) s = 0;
  s = Math.floor(s);
  const h = Math.floor(s / 3600), m = Math.floor(s % 3600 / 60), sec = s % 60;
  const mm = h ? String(m).padStart(2, '0') : String(m);
  return (h ? h + ':' : '') + mm + ':' + String(sec).padStart(2, '0');
}
function renderList() {
  const el = $('playlist'); el.innerHTML = '';
  playlist.forEach((it, i) => {
    const d = document.createElement('div');
    d.className = 'plItem' + (i === nowIdx ? ' now' : '');
    d.textContent = (i + 1) + '. ' + it.name;
    d.onclick = () => playAt(i);
    el.appendChild(d);
  });
}
function playAt(i) {
  if (i < 0 || i >= playlist.length) return;
  nowIdx = i;
  clearSub();
  v.src = playlist[i].src;
  $('title').textContent = playlist[i].name;
  document.title = playlist[i].name + ' - EasyPlayer';
  $('dropHint').style.display = 'none';
  renderList();
  v.play().catch(() => {});
}
function addFiles(files) {
  const media = [], subs = [];
  for (const f of files) {
    if (/\.(srt|vtt)$/i.test(f.name)) subs.push(f); else media.push(f);
  }
  if (media.length) {
    const start = playlist.length;
    for (const f of media) playlist.push({ name: f.name, src: URL.createObjectURL(f) });
    renderList();
    if (nowIdx < 0) playAt(start);
    else toast(media.length + '개 파일이 재생목록에 추가됐습니다');
  }
  for (const f of subs) loadSubFile(f);
}
function clearSub() {
  if (subTrackEl) { subTrackEl.remove(); subTrackEl = null; }
}
async function loadSubFile(f) {
  let text = await f.text();
  if (/\.srt$/i.test(f.name)) {
    text = 'WEBVTT\n\n' + text.replace(/\r+/g, '')
      .replace(/(\d{2}:\d{2}:\d{2}),(\d{3})/g, '$1.$2');
  }
  clearSub();
  const url = URL.createObjectURL(new Blob([text], { type: 'text/vtt' }));
  subTrackEl = document.createElement('track');
  subTrackEl.kind = 'subtitles'; subTrackEl.label = f.name;
  subTrackEl.srclang = 'ko'; subTrackEl.src = url; subTrackEl.default = true;
  v.appendChild(subTrackEl);
  subTrackEl.addEventListener('load', () => {
    if (v.textTracks.length) v.textTracks[0].mode = 'showing';
  });
  toast('자막 불러옴: ' + f.name);
}

// controls
$('playBtn').onclick = () => { if (v.src) (v.paused ? v.play() : v.pause()); };
v.addEventListener('play', () => $('playBtn').textContent = '⏸ 일시정지');
v.addEventListener('pause', () => $('playBtn').textContent = '▶ 재생');
v.addEventListener('ended', () => { if (nowIdx + 1 < playlist.length) playAt(nowIdx + 1); });
v.addEventListener('error', () => {
  if (v.src) toast('이 파일은 크롬이 재생하지 못하는 형식/코덱입니다. (AC3/DTS 오디오, AVI 등)', 6000);
}, true);
v.addEventListener('timeupdate', () => {
  $('cur').textContent = fmt(v.currentTime);
  if (v.duration) $('seek').value = Math.round(v.currentTime / v.duration * 1000);
});
v.addEventListener('loadedmetadata', () => $('dur').textContent = fmt(v.duration));
$('seek').addEventListener('input', e => {
  if (v.duration) v.currentTime = e.target.value / 1000 * v.duration;
});
$('prevBtn').onclick = () => playAt(nowIdx - 1);
$('nextBtn').onclick = () => playAt(nowIdx + 1);
$('openBtn').onclick = () => $('fileInput').click();
$('fileInput').onchange = e => { addFiles([...e.target.files]); e.target.value = ''; };
$('subBtn').onclick = () => $('subInput').click();
$('subInput').onchange = e => { if (e.target.files[0]) loadSubFile(e.target.files[0]); e.target.value = ''; };
$('listBtn').onclick = () => $('playlist').classList.toggle('open');
$('rate').onchange = e => v.playbackRate = parseFloat(e.target.value);
$('vol').oninput = e => { v.volume = e.target.value / 100; v.muted = false; };
$('muteBtn').onclick = () => { v.muted = !v.muted; $('muteBtn').textContent = v.muted ? '🔇' : '🔊'; };
$('fsBtn').onclick = toggleFs;
function toggleFs() {
  if (document.fullscreenElement) document.exitFullscreen();
  else $('stage').requestFullscreen().catch(() => {});
}
v.addEventListener('click', () => { if (v.src) (v.paused ? v.play() : v.pause()); });
v.addEventListener('dblclick', toggleFs);

// drag & drop
const stage = $('stage');
['dragenter', 'dragover'].forEach(ev => stage.addEventListener(ev, e => {
  e.preventDefault(); stage.classList.add('dragging');
}));
['dragleave', 'drop'].forEach(ev => stage.addEventListener(ev, e => {
  e.preventDefault(); stage.classList.remove('dragging');
}));
stage.addEventListener('drop', e => addFiles([...e.dataTransfer.files]));

// keyboard
document.addEventListener('keydown', e => {
  if (e.target.tagName === 'INPUT' || e.target.tagName === 'SELECT') return;
  const k = e.key.toLowerCase();
  if (k === ' ' || k === 'k') { e.preventDefault(); $('playBtn').click(); }
  else if (k === 'arrowright') v.currentTime = Math.min(v.duration || 0, v.currentTime + 10);
  else if (k === 'arrowleft') v.currentTime = Math.max(0, v.currentTime - 10);
  else if (k === 'arrowup') { v.volume = Math.min(1, v.volume + 0.1); $('vol').value = v.volume * 100; }
  else if (k === 'arrowdown') { v.volume = Math.max(0, v.volume - 0.1); $('vol').value = v.volume * 100; }
  else if (k === 'f') toggleFs();
  else if (k === 'm') $('muteBtn').click();
});

// caption settings: the launcher opens a normal Chrome window with the
// same dedicated profile at chrome://settings/accessibility.
// (This --app window has no address bar, so there is no other way in.)
function openCaptionSettings() {
  fetch('open-caption-settings', { method: 'POST' })
    .then(r => {
      if (!r.ok) throw new Error(r.status);
      toast('자막 설정 창을 열었습니다. 실시간 자막/실시간 번역 토글과 언어 팩을 확인하세요.', 6000);
    })
    .catch(() => toast('자막 설정 창을 열지 못했습니다. 크롬이 설치되어 있는지 확인하세요.', 6000));
}
$('settingsBtn').onclick = openCaptionSettings;
$('guideSettingsBtn').onclick = openCaptionSettings;

// guide overlay
function showGuide() { $('guide').classList.add('open'); }
$('guideBtn').onclick = showGuide;
$('guideClose').onclick = () => {
  $('guide').classList.remove('open');
  if ($('guideNever').checked) localStorage.setItem('epGuideSeen', '1');
};
if (!localStorage.getItem('epGuideSeen')) showGuide();

// server playlist (files passed on command line) + heartbeat
fetch('playlist.json').then(r => r.json()).then(items => {
  if (items && items.length) {
    playlist = items.concat(playlist);
    renderList();
    playAt(0);
  }
}).catch(() => {});
setInterval(() => fetch('heartbeat').catch(() => {}), 5000);
fetch('heartbeat').catch(() => {});
window.addEventListener('pagehide', () => navigator.sendBeacon('bye'));
</script>
</body>
</html>
)EPHTML";
