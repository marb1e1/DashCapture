# Dash Capture
# EN

**Dash Capture** is a Geode recording mod for Geometry Dash. Record constant-frame-rate MP4s from inside the game and save game audio and your microphone on separate tracks.

**v1.0.0 · by marb1e_**

## Installation and quick start

1. Download `dashcapture.recorder.geode` from Releases.
2. Close the game and place the file in the `geode/mods` folder inside your Geometry Dash installation.
3. Launch the game. Dash Capture downloads FFmpeg automatically the first time, so an internet connection is required for setup. If setup fails, open Dash Capture and select **Retry setup**. [FFmpeg 9.1 Essentials release](https://github.com/GyanD/codexffmpeg/releases/tag/9.1)
4. Open settings from the Dash Capture icon on the main menu or press **F10**. Press **F9** to start or stop recording.

| Default hotkey | Action |
| --- | --- |
| `F9` | Start or stop recording, or cancel the start countdown |
| `F10` | Open Dash Capture |
| `F8` | Mark a highlight while recording. Enable **Highlight markers** first. |

You can change the hotkeys in Geode's mod settings. Hover over a **`?`** next to a setting to see what it does and how it affects quality or performance.

## Features

- **Constant-frame-rate recording** — Choose from resolution options between 360p and 2160p and frame rates of 24, 30, 48, 60, 90, or 120 FPS. If a capture briefly arrives late, the recorder holds the last image to keep playback evenly timed.
- **Hardware encoding** — Choose H.264, HEVC, or AV1. **Auto** checks for compatible encoders and prefers a GPU separate from the game renderer when available.
- **Separate game and microphone audio** — Save both sources on separate tracks in one MP4. Use **Audio → Mic settings** to select an input, adjust gain, or monitor your microphone. Enable **Save a mixed copy** to create a shareable file with both sources playing together.
- **Webcam and heart rate overlays** — Show your camera and BPM from a compatible Bluetooth LE heart rate sensor. Use **Edit layout** to adjust placement, size, the webcam border, and the BPM font and color.
- **JSON presets** — Choose Performance, Balanced, or High detail in **Presets**, or save your own settings. Use **Export JSON** to share a preset and **Import JSON → Apply** to load it. Each PC manages its own recording folder and device selections.
- **Advanced recording controls** — Adjust automatic bitrate quality, keyframe interval, a 3-, 5-, or 10-second start countdown, and an automatic stop timer. Highlight markers are saved as an SRT file alongside the MP4.
- **Recording stats** — Open **Stats** to see the output FPS, new frames per second, repeated frame percentage, buffer drops, and save time for the last recording.

## Recording location

Recordings go to **Videos → Dash Capture** by default. Change the folder under **Advanced → Recording folder → Choose folder**. **Open recordings** opens the current folder, and **Play last MP4** opens the most recent video saved during this game session.

Filenames use the local recording start time, for example `2026-11-28_21-34-08.mp4`.

## Compatibility

- **Windows 11 x64**, **Geometry Dash 2.2091**, and **Geode 6.0.0**
- Use windowed or borderless windowed mode. Resizing or minimizing the game window ends the current recording.
- HEVC and AV1 require a GPU and driver that support the selected codec. H.264 CPU encoding limits resolution and frame rate according to the available hardware.

## Building from source

You’ll need MSVC with C++23 support, the Windows SDK with C++/WinRT headers, CMake 3.25 or later, Ninja, the Geode CLI, and Geode SDK v6.0.0.

Set `GEODE_SDK` to your Geode SDK directory, then run the following commands in an x64 Developer PowerShell.

```powershell
geode sdk install-binaries
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DGEODE_DISABLE_CLI_CALLS=ON
cmake --build build --target DashCapture
geode package new . --binary (Resolve-Path '.\build\DashCapture.dll').Path --output '.\build\dashcapture.recorder.geode'
```
# KR

**Dash Capture**는 Geometry Dash용 Geode 녹화 모드입니다. 게임 소리와 마이크를 각각의 트랙에 저장하고, 고정 프레임률 MP4를 게임 안에서 바로 녹화할 수 있습니다.

**v1.0.0 · by marb1e_**

## 설치 및 사용

1. Releases에서 `dashcapture.recorder.geode`를 다운로드합니다.
2. 게임을 종료한 뒤 파일을 Geometry Dash 설치 폴더의 `geode/mods`에 넣습니다.
3. 게임을 실행합니다. 처음 한 번은 FFmpeg를 자동으로 다운로드하므로 인터넷 연결이 필요합니다. 다운로드가 실패하면 Dash Capture에서 **Retry setup**을 누릅니다. [FFmpeg 9.1 Essentials 배포 페이지](https://github.com/GyanD/codexffmpeg/releases/tag/9.1)
4. 메인 메뉴의 Dash Capture 아이콘이나 **F10**으로 설정을 열고, **F9**로 녹화를 시작하거나 종료합니다.

| 기본 단축키 | 기능 |
| --- | --- |
| `F9` | 녹화 시작·종료 또는 시작 카운트다운 취소 |
| `F10` | Dash Capture 열기 |
| `F8` | 녹화 중 하이라이트 표시. **Highlight markers**를 켜야 합니다. |

단축키는 Geode 모드 설정에서 변경할 수 있습니다. 설정 옆 **`?`**에 마우스를 올리면 기능과 화질·성능에 미치는 영향을 확인할 수 있습니다.

## 주요 기능

- **고정 프레임률 녹화** — 360p부터 2160p까지의 해상도 옵션과 24·30·48·60·90·120 FPS를 지원합니다. 캡처가 잠시 비면 직전 화면을 사용해 MP4의 재생 간격을 일정하게 유지합니다.
- **하드웨어 인코딩** — H.264, HEVC, AV1을 선택할 수 있습니다. **Auto**는 호환되는 인코더를 확인하고, 가능하면 게임과 별도의 GPU를 우선 사용합니다.
- **게임·마이크 분리 녹음** — 게임 소리와 마이크를 한 MP4 안의 별도 트랙에 저장합니다. 입력 장치, 마이크 음량, 실시간 모니터링은 **Audio → Mic settings**에서 설정할 수 있습니다. 두 소리를 함께 재생할 공유용 파일이 필요하면 **Save a mixed copy**를 켜세요.
- **웹캠·심박수 오버레이** — 웹캠과 호환되는 Bluetooth LE 심박 센서의 BPM을 영상에 표시할 수 있습니다. **Edit layout**에서 위치와 크기, 웹캠 테두리, BPM 글꼴과 색상을 조절합니다.
- **JSON 프리셋** — **Presets**에서 Performance, Balanced, High detail을 선택하거나 직접 설정을 저장할 수 있습니다. **Export JSON**으로 내보내고 **Import JSON → Apply**로 불러옵니다. 저장 폴더와 장치 선택은 PC별로 관리됩니다.
- **고급 녹화 설정** — Auto 비트레이트의 압축 강도, 키프레임 간격, 3·5·10초 시작 카운트다운, 자동 종료 시간을 설정할 수 있습니다. 하이라이트는 MP4 옆에 SRT로 저장됩니다.
- **녹화 통계** — **Stats**에서 최근 녹화의 출력 FPS, 초당 새로 캡처한 화면 수, 반복 프레임 비율, 버퍼 누락 횟수와 저장 시간을 확인할 수 있습니다.

## 저장 위치

기본 저장 폴더는 Windows의 **동영상 → Dash Capture**입니다. **Advanced → Recording folder → Choose folder**에서 변경할 수 있습니다. **Open recordings**는 현재 폴더를 열고, **Play last MP4**는 이번 게임 실행 중 마지막으로 저장한 영상을 재생합니다.

파일 이름에는 녹화를 시작한 현지 시각이 들어갑니다. 예를 들어 `2026-11-28_21-34-08.mp4`로 저장됩니다.

## 지원 환경

- **Windows 11 x64**, **Geometry Dash 2.2091**, **Geode 6.0.0**
- 창 모드 또는 테두리 없는 창 모드에서 녹화할 수 있습니다. 창 크기를 바꾸거나 최소화하면 현재 녹화가 종료됩니다.
- HEVC와 AV1은 해당 코덱을 지원하는 GPU와 드라이버가 필요합니다. H.264를 CPU로 인코딩하는 경우 하드웨어에 따라 녹화 해상도와 FPS가 제한됩니다.

## 소스 빌드

C++23을 지원하는 MSVC, Windows SDK와 C++/WinRT 헤더, CMake 3.25 이상, Ninja, Geode CLI와 SDK v6.0.0이 필요합니다.

`GEODE_SDK` 환경 변수를 Geode SDK 폴더로 설정한 뒤, x64 Developer PowerShell에서 실행합니다.

```powershell
geode sdk install-binaries
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DGEODE_DISABLE_CLI_CALLS=ON
cmake --build build --target DashCapture
geode package new . --binary (Resolve-Path '.\build\DashCapture.dll').Path --output '.\build\dashcapture.recorder.geode'
```
