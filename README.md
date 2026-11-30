<img src="icon/icon-256.png" width="96" alt="BetterSpaces icon">

# BetterSpaces

A menu bar app that removes the pause after swiping between Spaces on a 120Hz Mac.

On ProMotion displays, macOS keeps input blocked for roughly half a second after the Space
slide looks finished: the desktop has landed, but clicks and typing don't register yet.
BetterSpaces takes over the slide the moment your fingers lift, carries it to exactly 100%,
and ends the gesture there. macOS has nothing left to animate, so the new Space takes input
about 20ms after it lands.

While your fingers are down, the desktop follows them exactly as it does without the app.

## Install

1. Download `BetterSpaces-x.y.zip` from [Releases](../../releases) and unzip it.
2. Move `BetterSpaces.app` to Applications and open it.
3. Grant it **Accessibility** when asked (System Settings → Privacy & Security →
   Accessibility). The menu bar icon changes from `⇄!` to `⇄` once it is active.

Releases are signed and notarized by Apple.

**Requirements:** an Apple Silicon Mac. Built and tested on macOS 27 with a built-in
ProMotion display. Earlier macOS versions are untested.

## Menu

- **Enabled** — turn it off to get macOS's own switching back (icon shows `⇄·`).
- **Launch at Login**
- **Glide Speed** — how long the slide takes after you lift: 0.22s, 0.30s, 0.38s or 0.50s.
- **Debug Logging** — writes swipe events to `~/Library/Logs/BetterSpaces/events.log`.

## What it does and doesn't touch

- It changes the three- or four-finger trackpad swipe between Spaces. Ctrl+arrow switching
  and Mission Control are left alone.
- Swiping again mid-slide works: you can catch a moving desktop, reverse it, or chain
  several Spaces in a row.
- A different gesture that starts while a slide is still running (for example a swipe up for
  Mission Control within the first few tenths of a second) is ignored.

## Known issues

- Swiping into the first or last Space is handed to macOS, which runs its own bounce. Swipes
  in the next second or two can take 0.1–0.4s to accept input.
- Rarely (about 1 in 150 swipes in testing), a quick chain of swipes lands one Space away
  from where it should. The next swipe behaves normally.
- It relies on undocumented macOS behaviour, so a macOS update can break it. Turning off
  **Enabled** or quitting restores stock behaviour immediately.

## Privacy

BetterSpaces needs Accessibility access to read and send trackpad gesture events. It reads
only gesture events, makes no network connections, and stores nothing except your glide
speed and, if you turn it on, the debug log.

## Build from source

Needs Xcode's command line tools.

```
./build.sh             # builds build/BetterSpaces.app
./build.sh install     # builds, replaces /Applications/BetterSpaces.app, launches it
./release.sh           # signed, notarized zip in dist/ (needs a Developer ID certificate)
```

With a Developer ID certificate in your keychain, every build has the same signature and
macOS keeps the Accessibility permission. Without one the app is ad-hoc signed and you
grant the permission again after each build.

- `src/GlideEngine.c` — event tap, gesture state machine, the spring that draws the slide
- `src/EventSerialize.c` — macOS 27 event format for synthetic Dock swipes
- `src/AppMain.swift` — menu bar UI, saved speed, launch at login
- `icon/make-icon.swift` — draws the app icon (`swift icon/make-icon.swift`)

## Credit

The synthetic Dock-swipe events are based in part on
[InstantSpaceSwitcher](https://github.com/jurplel/InstantSpaceSwitcher) by jurplel (MIT, see
`LICENSE-InstantSpaceSwitcher.txt`).

## License

MIT, see `LICENSE`.
