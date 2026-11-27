# Dash Capture

Geometry Dash 2.2091과 Geode 6.0.0용 Windows x64 녹화 모드.

## 설치와 녹화

1. 게임을 종료하고 `dashcapture.recorder.geode`를 Geometry Dash 설치 폴더의 `geode\mods`에 넣는다. 이전 버전이 있다면 같은 파일로 교체한다.
2. 게임을 실행하면 모드가 처음 한 번 [FFmpeg 9.1 Essentials](https://github.com/GyanD/codexffmpeg/releases/tag/9.1)를 자동으로 받는다. 약 35MB이며, 인터넷이 필요하다. 이후에는 모드 전용 데이터 폴더의 사본을 사용한다. 준비가 실패하면 설정 창의 **Retry setup**을 누른다.
3. 메인 메뉴의 Dash Capture 아이콘이나 **F10**으로 설정 창을 연다. **Start recording** 또는 **F9**로 녹화하고 **F9**를 다시 누르면 저장된다. 단축키는 모드 설정에서 바꿀 수 있다.
4. 기본 저장 위치는 Windows의 **동영상 → Dash Capture** 폴더다. **Advanced → Recording folder → Choose folder**에서 바꾸고, **Use default**로 초기화할 수 있다. **Open recordings**로 현재 폴더를 열 수 있다. 게임을 종료하기 전에 저장 완료 알림을 확인한다.
5. 파일명에는 녹화를 시작한 Windows 현지 시각이 들어간다. 예를 들어 `2026-11-27_21-34-08.mp4`로 저장된다. 같은 시각의 이름이 이미 있으면 `_02`, `_03`처럼 번호가 붙는다.

MP4의 **Geometry Dash** 트랙에는 게임 소리가, **Microphone** 트랙에는 **Mic settings**에서 선택한 입력의 소리가 들어간다. 마이크 녹음은 설정에서 끌 수 있다. 일반 재생기는 기본으로 지정된 게임 소리만 재생할 수 있다. 공유용으로 두 소리를 함께 재생하려면 설정의 **Export mixed audio copy**를 켠다. 별도로 생성되는 `-mixed.mp4`에는 혼합 트랙이 들어간다.

## 녹화 설정

- **Video** 탭에서 360p·480p·540p·720p·900p·1080p·1440p·2160p와 24·30·48·60·90·120 FPS를 각각 고를 수 있다. 저장 영상은 시작 시 결정된 FPS로 일정하게 재생된다. 해상도는 게임 창 크기에 맞춰진다. 코덱은 H.264·HEVC·AV1 중 선택한다.
- 설정 옆의 **?**에 마우스를 올리면 기능과 성능에 주는 영향을 확인할 수 있다. 도움말은 Windows 표시 언어에 따라 한국어 또는 영어로 표시된다.
- **Overlays** 탭에서 **Webcam**과 **Heart rate (BLE)**를 각각 켜고 **Edit layout**을 연다. 16:9 미리보기에서 해당 오버레이를 드래그하거나 X/Y를 0.1% 단위로 입력한다. 캠의 **Width**와 심박수의 **Text scale**로 표시 크기를 조절한다. 기존 모서리 위치는 X/Y 설정의 기본값으로 이어진다.
- **Webcam**은 테두리 색상(RGB HEX), 두께(1080p 기준 0~24px), 둥글기(짧은 변의 0~50%)를 고를 수 있다. **Heart rate**는 `142 BPM` 같은 텍스트를 배경 없이 표시하고, 글꼴·글자 크기·색을 바꿀 수 있다. 미리보기의 캠과 BPM은 배치를 확인하는 샘플이다. 설정은 다음 녹화에 적용된다.
- **Heart rate (BLE)**는 표준 Bluetooth LE Heart Rate Service를 사용한다. **Choose device**에서 Windows가 기억하는 센서를 고르거나, **Auto-detect Bluetooth LE**를 선택해 녹화 시작 시 광고 중인 심박 센서를 찾을 수 있다. 연결이 끊겨 최근 측정값이 사라지면 배지가 숨겨진다.
- **Show cursor outside levels**를 켜면 메뉴 녹화에서 게임 창 위의 커서가 보이고 레벨에 진입한 동안은 숨겨진다. 기본값은 켜짐이다.
- **Auto** 인코더는 게임이 사용하는 GPU를 확인하고 다른 GPU에서 지원하는 인코더를 먼저 시도한다. PC에서 확인한 장치로 H.264 직접 인코딩과 NVIDIA NVENC, Intel Quick Sync 또는 AMD AMF를 시험한다. 장치 지정이 실패하면 드라이버의 기본 장치로 시도하고, H.264의 GPU 인코더를 사용할 수 없으면 CPU 인코딩으로 넘어간다. 수동 인코더 선택도 지원한다. HEVC와 AV1은 해당 코덱을 지원하는 GPU와 드라이버가 필요하다.
- **Video bitrate → Auto**는 목표 해상도와 FPS를 유지하면서 장면에 따라 비트레이트를 조절한다. 지원되지 않는 드라이버는 해상도와 FPS에 맞는 호환 비트레이트를 사용한다. 비트레이트를 직접 설정하려면 3·6·10·16·24·32·48·64·96 Mbps 중에서 고른다. **Audio**의 AAC 비트레이트는 오디오 트랙당 96·160·256·320 kbps다.
- **Audio → Mic settings → Choose**에서 Windows 기본 입력을 따르거나 연결된 마이크를 지정할 수 있다. 지정한 장치를 뽑은 뒤에는 다시 연결하거나 다른 입력을 선택한다.
- **Microphone volume** 슬라이더는 0~200% 범위에서 조절할 수 있다. 기본값은 100%다. 설정한 음량은 마이크 트랙, 혼합 사본의 마이크 소리, 테스트에 반영된다.
- **Test mic**를 누르면 실시간 입력 레벨과 함께 Windows 기본 스피커 또는 헤드폰에서 마이크 소리를 들을 수 있다. 테스트는 최대 15초다. **Stop test**를 누르거나 창을 닫거나 녹화를 시작하면 일찍 끝난다. 스피커에서 울림이 생기면 헤드폰으로 확인한다.

## 프리셋과 고급 설정

- **Presets**에서 Performance(720p60), Balanced(1080p60), High detail(1440p60)을 골라 **Apply**한다. 설정을 바꾼 뒤 이름을 입력하고 **Save current**로 최대 32개까지 저장할 수 있다. **Update selected**는 선택한 프리셋에 현재 설정을 덮어쓴다.
- **Export JSON**은 선택한 프리셋을 파일로 내보낸다. **Import JSON**으로 로컬 목록에 추가한 뒤 **Apply**를 눌러 적용한다. 같은 이름의 파일을 가져오면 이름 뒤에 번호가 붙는다. 프리셋에는 영상, 오디오, 오버레이 및 고급 녹화 설정이 들어간다. 저장 폴더, 단축키, 마이크·웹캠·심박 센서의 장치 선택은 각 PC에서 관리한다.
- **Advanced → Auto bitrate quality**의 **Smaller files**, **Balanced**, **More detail**은 Auto 비트레이트의 목표와 상한을 조정한다. 직접 지정한 비트레이트는 **Video**에서 그대로 적용한다.
- **Keyframe interval**은 Auto 또는 1·2·4초를 고른다. 실제 간격은 인코더와 프레임 수에 따라 달라질 수 있다. **Auto-stop after**는 1·5·15·30·60분 뒤 녹화를 마감한다.
- **Start countdown**을 켜면 3·5·10초 뒤에 녹화를 시작한다. 카운트다운 중 녹화 단축키를 다시 누르면 취소된다.
- **Highlight markers**를 켠 뒤 녹화 중 **F8**을 눌러 구간을 표시한다. MP4와 같은 이름의 SRT가 함께 저장돼서 재생기나 편집기에서 타임스탬프를 확인할 수 있다. **Play last MP4**는 이번 실행에서 저장한 최근 녹화를 기본 재생기로 연다.
- **Stats**는 최근 녹화의 출력 FPS, 초당 새 화면 수, 반복 프레임 비율, 버퍼 누락, 저장 시간을 표시한다.

## 성능과 지원 범위

- 화면 녹화는 Windows Graphics Capture를 사용한다. 화면 복사, 오디오 캡처, 인코딩, 파일 쓰기는 게임 스레드 밖에서 실행한다.
- 녹화 시작 로그의 **Direct GPU**는 GPU 메모리에서 하드웨어 인코더로 직접 넘기는 경로를 뜻한다. CPU로 원본 픽셀을 복사하는 작업을 줄이지만, 녹화 중 실제 프레임 시간은 GPU 부하와 창 모드에 따라 달라질 수 있다.
- Geode 로그에서 게임 GPU, 캡처 GPU, 캡처 장치의 DXGI 우선순위 요청값과 조회값, 사용한 인코더와 비트레이트 방식을 볼 수 있다.
- GPU에서 지원하는 경우 화면 크기 조정과 NV12 변환을 GPU로 처리한다. H.264 하드웨어 인코더를 시작할 수 없으면 CPU 인코딩을 최대 720p 30fps, 논리 프로세서가 4개 이하인 PC에서는 최대 540p 24fps로 실행한다.
- 출력은 창의 비율을 유지하며 원본보다 확대하지 않는다. 녹화 파일은 고정 프레임률(CFR)을 사용한다. 새 화면을 받지 못한 프레임에는 마지막 화면을 넣어 오디오와 재생 시간을 맞춘다. 그 구간의 실제 움직임은 게임 화면이 갱신된 빈도에 따라 달라진다.
- 캡처가 한꺼번에 밀리면 최근 프레임을 우선 처리한다. Direct GPU는 별도 인코더 스레드에서 반복 프레임을 GPU 메모리 안에서 처리하고, FFmpeg 방식에서는 반복 프레임을 FFmpeg 내부에서 생성한다. Geode 로그에는 실제 출력 FPS, 전체 프레임, 반복 프레임과 버퍼가 찼을 때의 누락 수를 남긴다.
- 녹화 중에 인코딩된 영상과 오디오를 MP4로 기록한다. 종료 시 남은 데이터와 MP4 인덱스를 마감한다. 일반본과 혼합본을 함께 저장할 수 있다. 실시간 저장이 실패하면 임시 영상과 오디오로 다시 내보내고, Geode 로그에 저장 방식과 종료 후 걸린 시간을 남긴다.
- Windows 11에서 창 모드 또는 테두리 없는 창 모드를 사용한다. 창 크기가 바뀌거나 최소화되면 현재 녹화를 끝낸다. 저장에 실패하면 출력 폴더의 `.recording` 폴더에 임시 파일과 FFmpeg 오류 로그가 남을 수 있다.

## 소스 빌드

Windows x64용 Visual Studio 2026 Build Tools(MSVC 19.51 이상), 최신 Windows SDK와 C++/WinRT 헤더, CMake 3.25 이상, Geode SDK v6.0.0 및 Geode CLI 4.0.1 이상이 필요하다. Geode SDK의 Windows 바이너리를 `geode sdk install-binaries`로 준비하고 `GEODE_SDK` 환경 변수가 SDK를 가리키도록 설정한다. VS x64 개발자 셸에서 다음을 실행한다.

```powershell
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

생성된 `build\dashcapture.recorder.geode`를 사용한다.

## 모드 아이콘

`logo.png`는 기본 ImageGen 도구로 생성하고 Geode용 256 × 256 RGBA PNG로 변환했다.

> A polished original square 1:1 app icon for Dash Capture, a game screen recorder in Geode. One chunky mint-cyan angular viewfinder made of four rounded camera brackets frames one vivid coral-red circular record dot. Deep midnight teal rounded-square enamel tile, immediately recognizable silhouette and contrast at 32px. Refined arcade-game aesthetic, subtle depth, thick forms, restrained highlight, clean edges. Centered and fills 88% of the canvas. No words, letters, numbers, watermark, branded or copied game assets, and no extra symbols. True transparent background outside the tile.
