# Changelog

## TuneScape 7.0.0 — changes in this source tree

### Added

- Browse by genre or category with Quick Tags and check for updates automatically or from the app menu.
- Choose an album manually from compatible MusicBrainz candidates. Supported Qt builds can display WebP station icons and album artwork.

### Changed

- Reworked the main window into three panels with a collapsible Now Playing area, a dedicated playback bar and eight themes. Station loading appears inline without covering the list.
- Improved MusicBrainz matching with paginated searches, representative album selection, artwork fallbacks and explicit labels when an edition cannot be confirmed.
- Moved Radio Browser requests to cancellable asynchronous workflows; obsolete responses no longer replace the active view. Reused icons across views with bounded caches and decoding outside the UI thread.

### Fixed

- Centralized playback state and isolated stale callbacks when switching stations; improved stream recovery, recording shutdown and file-write error handling.
- Save configuration, Favorites and exported M3U playlists atomically. Improved validation of imported playlists and preservation of existing Favorites on failure.
- Kept transport and navigation accessible at 200% scaling on smaller logical work areas without reducing font or icon sizes.
- Added bounded local network error logs and optional, separate MusicBrainz diagnostics.

### Technical

- Validated the Windows reference build with Qt 6.12.0, MinGW GCC 15.1.0 and FFmpeg 9.0.1. qmake and CMake share the source manifest.
- Expanded automatic regression coverage for networking, playback, recording, metadata, themes, high-DPI layout, Quick Tags, updates and WebP.

## TuneScape 6.0.0

- Introduced a list-based Radio Browser with station icons, clearer information and a consistent highlight for the playing station.
- Improved country browsing, favorites, station actions, system-tray controls and the compact Now Playing experience.
- Added theme choices and refactored application internals.
- Removed legacy Tiles, dedicated Icecast browsing and Spectrum/FFT modes. Internet radio streams served by Icecast can still be played.

For earlier changes, see the [release history](https://github.com/grzesiekkedzior/TuneScape/releases).
