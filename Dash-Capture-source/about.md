# Dash Capture

Open the recorder from the Dash Capture icon on the main menu, or press F10. Use F9 to start or stop recording.

Recordings use the local start time in their filenames, for example `2026-11-27_21-34-08.mp4`.

Dash Capture prepares FFmpeg automatically on the first launch. The initial download needs internet access. The panel shows progress and lets you retry if setup fails.

Under Video, choose the resolution (360p to 2160p), frame rate (24 to 120 FPS), codec, encoder and bitrate. Recordings use a constant frame rate. The Auto encoder tests the available GPUs and prefers a compatible GPU separate from the game renderer. Auto bitrate adjusts to the scene to reduce file size. Hover over a question mark to see what the setting does.

Use Presets to save named recording settings or import and export a JSON file. Under Advanced, choose the recording folder, automatic bitrate quality, keyframe interval, start countdown and recording time limit. Enable highlight markers and press F8 during recording to export an SRT alongside the MP4. Stats shows capture, duplicate and dropped frame counts for the last recording.

Under Overlays, enable a webcam or a Bluetooth LE heart rate sensor, then open Edit layout. Drag the overlay in the preview or enter X and Y. Set the webcam border color, width and rounding, or choose a font, size and color for the heart rate. Show cursor outside levels includes the pointer in menus and hides it during levels.

Under Audio, open Mic settings to choose an input and set its volume. Use Test mic to see the input level and listen through your Windows default output for up to 15 seconds. The MP4 contains separate Geometry Dash and microphone audio tracks when microphone recording is enabled. You can also save a mixed copy.
