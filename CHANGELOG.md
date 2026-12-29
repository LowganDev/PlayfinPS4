# Changelog

## 2.5.3 (2026-12-29)

### Improvements

- The library and the albums now move by whole rows: no more row cut in half at the top.
- Videos and downloads come faster from a server that is far away, over the Internet.

### Fixes

- When the network was cut during a video, Playfin took it for the end: the next episode played, or the player closed.
  The video now goes on by itself from the same place, or an error shows with Try again.
- After such a cut, the place where you were in the video could be lost, and Try again went back to where it had started.
- A video now starts again by itself when the console comes back from rest mode.
- A subtitle in a separate file, chosen from the start, did not show.
- The picture could stand still without the loading spinner after a jump in the video.
- Skip intro did nothing when it was pressed while the video was still loading.

## 2.5.2 (2026-12-28)

### Improvements

- FFmpeg is updated to 7.1.6 for its security fixes.

### Fixes

- Playfin could crash with the error CE-34878-0 while playing or closing videos of certain widths, such as 856 or
  1080 pixels. (reported by @Fazziebucha)
- A video filmed upright on a phone could crash Playfin. It now plays the right way up.
- Closing a video played from a USB drive could crash Playfin.
- The touchpad did nothing. It now refreshes the home and searches the channels in Live TV, as its hint says.
- A crash report could describe the wrong crash. It now keeps the right one, and asks what you were doing.

## 2.5.1 (2026-12-16)

- Fixed: Playfin could close at start with the error CE-34878-0. The PS4's C library gave all of Playfin's
  threads the same number, so two of them starting together looked like an endless loop.

## 2.5.0 (2026-12-16)

- A smoother interface: only the parts of the screen that change are drawn again, and the menus run at 60 frames a
  second instead of 30. On a PS4 a frame of the home takes about half the time, on every theme. (original
  contribution by @laika02)
- Quicker navigation: shorter animations, a held direction repeats sooner, and a row of cards moves only when the
  focus reaches its edge. (original contribution by @laika02)
- A card stays as it is under the quick look or the menu opened from it, and the button that deletes a download
  turns red when it is selected.

## 2.4.1 (2026-12-06)

- Fixed: Arabic text showed as empty boxes. Arabic and Hebrew now read right to left, and Thai, Georgian,
  Armenian and Ethiopic show too.

## 2.4.0 (2026-12-03)

- Requests: a film or a series your server does not have yet can be asked for from the search, through Seerr.
  It works by itself when the server has the Jellyfin Enhanced plugin set up with Seerr; otherwise give your
  Seerr's address in the settings (no password is asked: Playfin signs in with your Jellyfin account). Series are
  asked for by season, and your request limit is shown when the server sets one.
- The left stick moves in the menus and seeks in the player, like the arrows.
- After a crash, Playfin offers to report it at its next start: a QR code opens a ready-made report on GitHub with
  the crash's details, nothing is sent without you. It can be turned off in the settings.
- Fixed: Playfin could crash while starting, when it opened two secure connections at the same moment.
- Fixed: in a dialog, two buttons with long labels could go past its edge.
- Known limit: a Seerr with a self-signed certificate cannot be added by its address (through the plugin it works).

## 2.3.3 (2026-11-30)

- Fixed: on some firmware versions (reported on 6.72), Playfin showed in a quarter of the screen. The cause was not
  the one 2.3.2 addressed: the console's own shaders do not list their inputs in the same order on every firmware,
  and Playfin now checks that order at start.

## 2.3.2 (2026-11-30)

- L1 and R1 switch between the tabs.
- A new home-screen icon with the Jellyfin logo.
- Fixed: Playfin could close by itself when the server had dropped a connection (after a long pause or a wake from
  rest mode).
- Fixed: on a PS4 Pro, Playfin filled only a quarter of the screen.

## 2.3.1 (2026-11-20)

- Added HDMI-CEC support: you can now use your TV's remote in Playfin without even touching the controller, if
  "Enable HDMI Device Link" is on in the PS4's settings and your TV is compatible.

## 2.3.0 (2026-11-16)

- A whole season marked watched or unwatched in one press: the "Season watched" button on a series.
- Added a light mode, Plein jour, for true psychopaths.
- Fixed: once the update was downloaded, the text of the banner at the top of the settings went past it.

## 2.2.1 (2026-11-11)

- Downloads can be paused and resumed from the Downloads tab (✕ on a download on its way, the hint says which); a
  paused download, or one stopped by closing Playfin, goes on from where it was instead of starting over, on the
  console or a USB drive.
- The order of the downloads waiting can be changed (L1 / R1 in the Downloads tab).
- A message says when a download is finished.
- Subtitles: their size (small to larger) and a dark background behind them, in Settings › Lecture.
- ElegantFin's and Finimalism's cards cast a soft shadow, as in the originals.
- The update packages of versions already installed are removed from /data/pkg at start.

## 2.2.0 (2026-11-11)

- Themes: Settings › Affichage › Thème offers Projecteur and five themes in the style of the Jellyfin community's
  best-known ones (ElegantFin, Ultrachromic, Abyss, Zesty, Finimalism): colours, background, cards, focus, tabs and
  font. The accent colour still goes on top of any theme. The themes' authors are credited in the licences page.
- Seeking shows the picture at the target time above the bar, from the server's trickplay pictures (Jellyfin 10.9
  and later, when the library has them).
- Playback speed in the player's menu, from 0.5× to 2×, kept for the next episode.
- Downloads show the time left (on the film's button and in the Downloads tab) and, in the tab, the speed.
- Fixed: pressing a film's download button while it downloads closed Playfin with an error.

## 2.1.0 (2026-11-10)

- Software update: Settings › Mise à jour finds a newer Playfin, downloads its package to /data/pkg and checks it;
  a dot on the settings tab when one is out, and a banner at the top of the settings (focused first: ✕
  downloads it, then tells how to install it).
- USB drives: a "USB drive" card among the libraries opens the drive; its folders, videos and music play without
  the server (subtitle files beside a video are offered in its track menu). Reached through GoldHEN's FTP server,
  which must be on.
- Downloads tab: everything downloaded and on its way in the navigation bar; "Save to" chooses the PS4 or a USB
  drive (its Playfin folder).
- Intro and credits skipping for videos the server has no markers for: chapters named as an intro or credits.
- Files played without the server (downloads, USB drives): their own audio and subtitle tracks in the menu.
- Live TV: channels with an https stream play straight from it on the console too (2.0 sent them through the
  server after a test made without Internet access).

## 2.0.1 (2026-11-09)

- A new look on the PS4 home screen: two play triangles in Jellyfin's purple-to-blue gradient, with "Playfin."
  and "Jellyfin client for PS4".

## 2.0.0 (2026-11-09)

Playfin 2.0 brings Playfin close to the Jellyfin experience on a PS4: a home laid out as in Jellyfin, a
smoother interface, downloads, a much richer player, and Live TV that works with M3U lists and XMLTV guides.

#### Highlights
- **Home as in Jellyfin:** your libraries first (in the order you choose), then Resume, Next up, what is on TV,
  your downloads and the latest additions, on larger cards. The date and time in the header.
- **Smoother:** the interface runs at a steady 30 frames a second on the console (12 to 15 before on the home
  screen and the details pages).
- **Downloads:** films, episodes and whole seasons kept on the console and played without the server.
- **Next episode:** a card at the end of an episode plays the next one, across seasons. L2 / R2 held 3 s play
  the previous or next episode.
- **Button hints:** what each button does on the current screen, at the bottom left.

#### Player
- Seeking with ← → or L1 / R1: 10 s, faster while held.
- Volume, picture size and fit (whole, fill, stretch, smaller for TVs that cut the edges), the time it ends.
- □ hides the bar, even when paused.
- Play method in the settings: automatic, always direct play, or always the server's transcode.

#### Browsing
- Details: the version's quality (4K, HDR10, Dolby Vision, 5.1…), the cast and crew, each person's films and
  series, the version to play.
- Libraries: an A–Z jump (← in the first column) and a quick look at any title (△).
- Search: an on-screen keyboard that searches while you type; people, music and channels too; L2 / R2 narrow
  the results to one kind.

#### Music
- Genres and songs, a genre's albums, the volume.
- A visualizer behind Now Playing: bars, mirrored bars or a wave (□ changes it).

#### Live TV
- M3U channels play straight from their source, through the server when their source cannot be reached; a
  channel that stops is reopened by itself.
- An XMLTV guide read on the console (Settings › TV guide) for servers without one.
- Favourite channels, filters (favourites, recently watched, films, sport, news, kids, radios), a channel
  search.

#### Also
- Each PS4 account starts on its own Jellyfin user; a sign-in can be shared with the accounts that have none.
- A screensaver after five idle minutes, with your films and series and the time.

#### Fixes
- Live TV channels and transcoded videos did not play since 1.0.0 ("This video cannot be played").
- Host names are resolved at once on the console (they took 5 s behind some routers).
- A long title no longer pushes a duration out of its row.

## 1.0.1 (2026-10-17)

- Home screen icon: the halo above "Playfin." in Jellyfin's purple-to-blue gradient.

## 1.0.0 (2026-10-17)

- Servers: several servers and several users per server, found on the network or added by address; sign-in with
  a password or Quick Connect; HTTPS with certificate pinning for self-signed servers.
- Home with Resume, Next up, what is on TV and the latest additions; libraries with sorting and filters,
  collections and playlists; details with seasons, favourites and watched marks; search with recent searches.
- Video: direct play or the server's transcode, audio and subtitle tracks (styled subtitles, every script
  including Japanese, Korean and Chinese), resume, intro and credits skipping, next episode.
- Music: albums, artists and playlists, a queue that keeps playing while browsing, Now playing, shuffle and
  repeat.
- Live TV: channels on now, a programme guide, recordings, watching a channel with channel change.
- Interface: made for the controller and the TV, 14 languages, an accent colour of your choice, a maximum
  playback quality, the third-party licences and copyright notices in the settings.
- Security: verified TLS, hardened player and picture decoding, logs without secrets.
