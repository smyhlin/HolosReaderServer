# Holos Reader Server

Holos Reader Server is a planned self-hosted text-to-speech companion for [HolosReader](https://github.com/smyhlin/HolosReader). The goal is to run speech synthesis on a machine you control and let the Android reader connect to it over your network.

**Status:** Project scaffold only. There is no server, container image, API, or download yet. Implementation is tracked in [HolosReader #142](https://github.com/smyhlin/HolosReader/issues/142).

## Planned first version

- Run a Linux container on a Linux host or on Windows using a Linux-container runtime.
- Serve one HolosTTS voice initially and stream audio so the reader can start before the entire passage is synthesized.
- Let users explicitly select their own server URL. Keep on-device narration available if the server is unavailable.
- Make it clear before use that the selected server receives book text. Plan authenticated connections, require secure transport for remote access, and avoid storing or logging book text by default.
- Measure time to first audio, uninterrupted playback, and how playback recovers from a dropped connection before expanding engine support.

## License

Project code is licensed under [MIT](LICENSE), matching HolosReader. Model weights, preset voices, and third-party runtimes have their own license terms and are not included here.
