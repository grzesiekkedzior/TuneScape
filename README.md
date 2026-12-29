# TuneScape

TuneScape is a free, open-source internet radio player built with C++17 and native Qt Widgets. It lets you discover stations, listen live, keep a personal Favorites library and record streams. Windows is the reference platform for the 7.0.0 source tree.

[Downloads](https://sourceforge.net/projects/tunescape/files/) · [GitHub Releases](https://github.com/grzesiekkedzior/TuneScape/releases) · [Project website](https://grzesiekkedzior.github.io/TuneScape-site/) · [Report an issue](https://github.com/grzesiekkedzior/TuneScape/issues)   
> [!NOTE]
> **TuneScape is now available for Android!**
>
> Android 7.0 and later.
>
> [Download for Android](https://sourceforge.net/projects/tunescape/files/Android/)
> | [GitHub Repository](https://github.com/grzesiekkedzior/TuneScape-Android)

![TuneScape 7.0.0 in the Obsidian theme, playing a station with Quick Tags, live metadata and album artwork visible](docs/images/tunescape-7-obsidian.png)

*Captured from the running Qt Widgets interface in Obsidian using a local demo stream, fictional stations and original artwork. The stations and album shown are not part of the live catalogue.*

## Features

- Discover community-maintained stations from [Radio Browser](https://www.radio-browser.info/): Top, Popular, New, country browsing, name search and **Quick Tags**.
- Save Favorites and exchange playlists with native Favorites files or **M3U**.
- Follow live **ICY metadata** in the collapsible **Now Playing** panel. TuneScape uses [MusicBrainz](https://musicbrainz.org/) and the [Cover Art Archive](https://coverartarchive.org/) when a match is available; you can choose among album candidates when offered.
- Record the current stream locally. Play, pause and stop from the main window, **MiniPlayer** or system tray.
- Choose from eight themes: **System, Dark, Classic, Cyberpunk, Nordic, Graphite, Ivory and Obsidian**.
- Check for updates automatically or on demand. TuneScape links to release information; it does not install updates.

## Downloads

Browse the [official files on SourceForge](https://sourceforge.net/projects/tunescape/files/) for published downloads, and [GitHub Releases](https://github.com/grzesiekkedzior/TuneScape/releases) for release notes and available assets. A version mentioned in this repository or a GitHub release entry does not by itself mean that a corresponding Windows installer is available.

## Building from source

Use a C++17 compiler that matches your Qt 6 kit. The application uses Qt Core, Gui, Widgets, Network, Multimedia, SVG and Concurrent. The tests also need Qt Test. Install Qt Image Formats for WebP support; it is required by the Windows release checks. The verified Windows reference kit uses **Qt 6.12.0, MinGW GCC 15.1.0 x64 and Qt Multimedia's FFmpeg 9.0.1 backend**. This kit is a tested configuration, not the minimum Qt version.

- **qmake:** open `TuneScape.pro` in Qt Creator, or from a new build directory run `qmake ../TuneScape.pro CONFIG+=release` followed by the make tool for your kit (e.g. `mingw32-make -j4`).
- **CMake/Ninja:** from the repository root run `cmake -S . -B build/cmake -G Ninja -DCMAKE_BUILD_TYPE=Release`, then `cmake --build build/cmake`. Set `CMAKE_PREFIX_PATH` to the Qt kit prefix when discovery requires it.
- **Tests and packaging:** see the [build notes](TuneScapeCore/BuildHelp.txt), [Windows build and test commands](tools/windows/README.md) and [Windows redistribution checklist](THIRD_PARTY_NOTICES.md#before-publishing-a-windows-build). Linux builds have a CI job but aren't qualified as a 7.0.0 release platform.

See the [changelog](CHANGELOG.md) for user-facing changes and [playback test notes](TuneScapeTests/PLAYBACK_INTEGRATION.md) for backend diagnostics.

## Diagnostics and issue reports

[Open a GitHub issue](https://github.com/grzesiekkedzior/TuneScape/issues) with your TuneScape version, platform, steps to reproduce and what you expected to happen. Contributions and documentation improvements are welcome.

TuneScape creates `network-errors.log` on the first significant network error. On Windows, look under `%LOCALAPPDATA%\TuneScape\logs`; on Linux, look under `$XDG_DATA_HOME/TuneScape/logs` (usually `~/.local/share/TuneScape/logs`). It retains up to three files of 1,000,000 bytes each. Logs are local; the application does not upload them. Use `--metadata-debug` for the separate opt-in MusicBrainz log, which may contain artist names and titles. Review logs before sharing them.

## License and acknowledgements

TuneScape is released under the [GNU General Public License v3.0](LICENSE). See [third-party notices](THIRD_PARTY_NOTICES.md) for component licenses, attributions and distribution requirements.

Thanks to the Qt, FFmpeg and WebP projects, and to the broadcasters and volunteers behind [Radio Browser](https://www.radio-browser.info/), [MusicBrainz](https://musicbrainz.org/), the [Cover Art Archive](https://coverartarchive.org/) and [Wikipedia](https://www.wikipedia.org/). Station logos, covers and metadata received from these services retain their own terms; availability varies by provider.

If you find TuneScape useful, a GitHub star, a bug report or a [donation](https://www.paypal.com/donate/?hosted_button_id=MW4VMJ8YHSZF2) helps support development.
