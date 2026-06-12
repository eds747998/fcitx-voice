# fcitx5-voice-asr

fcitx5 addon for microphone dictation with Alibaba Cloud DashScope/Bailian ASR.
It is meant for Wayland/Hyprland setups where fcitx5 is already the active input
method.

Press the configured hotkey once to start recording, press it again to stop.
After Alibaba Cloud returns text, the addon commits the recognized text to the
focused input context.

## Dependencies

- fcitx5 development headers
- libcurl
- jsoncpp
- ffmpeg
- PipeWire PulseAudio compatibility (`pipewire-pulse`) for the default recorder

Arch example:

```sh
sudo pacman -S fcitx5 cmake gcc pkgconf curl jsoncpp ffmpeg pipewire-pulse
```

## Build

```sh
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
sudo cmake --install build
fcitx5 -r
```

The default install directories are taken from fcitx5's pkg-config metadata.
If your distribution uses a different addon location, pass it explicitly:

```sh
cmake -B build -DFCITX5_ADDON_INSTALL_DIR=/usr/lib/fcitx5
```

## Configure

Create `~/.config/fcitx5/fcitx-voice.conf`:

```ini
ApiKey=sk-your_dashscope_api_key
Hotkey=Super+I

# Optional:
DashScopeEndpoint=wss://dashscope.aliyuncs.com/api-ws/v1/inference/
Model=paraformer-realtime-v2
FFmpegFormat=pulse
FFmpegInput=default
SampleRate=16000
MaxSeconds=60
StreamChunkMs=100
Punctuation=true
InverseTextNormalization=true
CommitTrailingSpace=false
DataInspection=true
InlineTips=true
DesktopNotifications=false
```

You can also provide credentials through environment variables:

```sh
export DASHSCOPE_API_KEY=sk-your_dashscope_api_key
export DASHSCOPE_WEBSOCKET_ENDPOINT=wss://dashscope.aliyuncs.com/api-ws/v1/inference/
```

The API key is your DashScope/Bailian key, usually starting with `sk-`. Do not
put AccessKey ID/secret values in this file.

`StreamChunkMs` controls the size of each audio chunk sent to DashScope. The
addon sends recorded chunks as quickly as the socket allows after you stop
recording, so shorter recordings commit much faster than real-time playback.

`InlineTips=true` shows a small fcitx input-panel hint near the cursor, such as
`🎙 录音中` and `🔴 正在识别`. `DesktopNotifications=false` disables the larger
system notification popups.

## Hyprland notes

Make sure fcitx5 is launched in your Hyprland session and that applications use
fcitx as their input method. A typical environment includes:

```ini
env = GTK_IM_MODULE,fcitx
env = QT_IM_MODULE,fcitx
env = XMODIFIERS,@im=fcitx
env = SDL_IM_MODULE,fcitx
exec-once = fcitx5 -d
```

The default recorder uses `ffmpeg -f pulse -i default`, which works on
PipeWire through `pipewire-pulse`. Change `FFmpegFormat` and `FFmpegInput` if
your microphone source has a different name.
