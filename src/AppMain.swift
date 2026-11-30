import AppKit
import ApplicationServices
import ServiceManagement

@MainActor
final class AppDelegate: NSObject, NSApplicationDelegate {
    private var statusItem: NSStatusItem!
    private var statusMenuItem: NSMenuItem!
    private var enableItem: NSMenuItem!
    private var loginItem: NSMenuItem!
    private var showIconItem: NSMenuItem!
    private var loggingItem: NSMenuItem!
    private var speedItems: [Int: NSMenuItem] = [:]
    private var spaceObserver: Any?
    private var retryTimer: Timer?

    private let durationKey = "glideDurationMs"
    private let hideIconKey = "hideMenuBarIcon"
    private let defaultDurationMs = 380

    // ~/Library/Logs/BetterSpaces/events.log, written only while Debug Logging is on
    private let logURL: URL = {
        let dir = FileManager.default.homeDirectoryForCurrentUser
            .appendingPathComponent("Library/Logs/BetterSpaces", isDirectory: true)
        try? FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        return dir.appendingPathComponent("events.log")
    }()

    func applicationDidFinishLaunching(_ notification: Notification) {
        let savedMs = UserDefaults.standard.integer(forKey: durationKey)
        sg_set_spring_duration(Double(savedMs > 0 ? savedMs : defaultDurationMs) / 1000.0)

        setupStatusBar()
        observeSpaceChanges()
        requestAccessibilityIfNeeded()
        tryStartEngine()
    }

    // Opening the app while it is already running brings a hidden menu bar icon back
    func applicationShouldHandleReopen(_ sender: NSApplication, hasVisibleWindows flag: Bool) -> Bool {
        UserDefaults.standard.set(false, forKey: hideIconKey)
        updateStatusDisplay()
        return false
    }

    func applicationWillTerminate(_ notification: Notification) {
        retryTimer?.invalidate()
        if let obs = spaceObserver {
            NSWorkspace.shared.notificationCenter.removeObserver(obs)
        }
        sg_destroy()
    }

    private func requestAccessibilityIfNeeded() {
        guard !AXIsProcessTrusted() else { return }
        let key = kAXTrustedCheckOptionPrompt.takeUnretainedValue() as String
        let options = [key: true] as CFDictionary
        _ = AXIsProcessTrustedWithOptions(options)
    }

    // The event tap can only be created once Accessibility is granted, so keep trying
    private func tryStartEngine() {
        if sg_init(logURL.path) {
            retryTimer?.invalidate()
            retryTimer = nil
            updateStatusDisplay()
            return
        }
        updateStatusDisplay()
        if retryTimer == nil {
            retryTimer = Timer.scheduledTimer(withTimeInterval: 1.0, repeats: true) { [weak self] _ in
                Task { @MainActor in
                    self?.tryStartEngine()
                }
            }
        }
    }

    private func observeSpaceChanges() {
        spaceObserver = NSWorkspace.shared.notificationCenter.addObserver(
            forName: NSWorkspace.activeSpaceDidChangeNotification,
            object: nil,
            queue: .main
        ) { _ in
            sg_notify_active_space_changed()
        }
    }

    private func setupStatusBar() {
        statusItem = NSStatusBar.system.statusItem(withLength: NSStatusItem.variableLength)
        updateStatusIcon(active: false)

        let menu = NSMenu()
        menu.delegate = self

        statusMenuItem = NSMenuItem(title: "Starting…", action: nil, keyEquivalent: "")
        statusMenuItem.isEnabled = false
        menu.addItem(statusMenuItem)

        menu.addItem(item("Open Accessibility Settings…", #selector(openAccessibilitySettings)))
        menu.addItem(.separator())

        enableItem = item("Enabled", #selector(toggleEnabled))
        menu.addItem(enableItem)
        loginItem = item("Launch at Login", #selector(toggleLaunchAtLogin))
        menu.addItem(loginItem)
        showIconItem = item("Show Menu Bar Icon", #selector(hideMenuBarIcon))
        showIconItem.state = .on
        menu.addItem(showIconItem)
        menu.addItem(.separator())

        let speedHeader = NSMenuItem(title: "Glide Speed", action: nil, keyEquivalent: "")
        speedHeader.isEnabled = false
        menu.addItem(speedHeader)

        let speeds: [(Int, String)] = [
            (220, "0.22 s (fastest)"),
            (300, "0.30 s"),
            (380, "0.38 s"),
            (500, "0.50 s (slowest)")
        ]
        for (ms, title) in speeds {
            let speedItem = item(title, #selector(selectSpeed(_:)))
            speedItem.tag = ms
            menu.addItem(speedItem)
            speedItems[ms] = speedItem
        }
        menu.addItem(.separator())

        loggingItem = item("Debug Logging", #selector(toggleLogging))
        menu.addItem(loggingItem)
        menu.addItem(item("Open Event Log", #selector(openLog)))
        menu.addItem(.separator())

        let quitItem = item("Quit BetterSpaces", #selector(quitApp))
        quitItem.keyEquivalent = "q"
        menu.addItem(quitItem)

        statusItem.menu = menu
        updateMenuCheckmarks()
    }

    private func item(_ title: String, _ action: Selector) -> NSMenuItem {
        let menuItem = NSMenuItem(title: title, action: action, keyEquivalent: "")
        menuItem.target = self
        return menuItem
    }

    // Menu bar icon: the app icon's three desktops as a template image, so macOS tints it
    // like every other menu bar icon. Filled centre = active, outlined centre = paused,
    // and a "!" beside it while waiting for the Accessibility permission.
    private func menuBarImage(filled: Bool) -> NSImage {
        let image = NSImage(size: NSSize(width: 22, height: 16), flipped: false) { _ in
            let y: CGFloat = 3.5, height: CGFloat = 9
            // Neighbouring desktops, cut off by the edges of the image
            NSColor.black.withAlphaComponent(0.45).setFill()
            for x in [CGFloat(-3), 19] {
                NSBezierPath(roundedRect: NSRect(x: x, y: y, width: 6, height: height),
                             xRadius: 2, yRadius: 2).fill()
            }
            let centre = NSRect(x: 5, y: y, width: 12, height: height)
            if filled {
                NSColor.black.setFill()
                NSBezierPath(roundedRect: centre, xRadius: 2, yRadius: 2).fill()
            } else {
                NSColor.black.setStroke()
                let outline = NSBezierPath(roundedRect: centre.insetBy(dx: 0.625, dy: 0.625),
                                           xRadius: 1.5, yRadius: 1.5)
                outline.lineWidth = 1.25
                outline.stroke()
            }
            return true
        }
        image.isTemplate = true
        return image
    }

    private func updateStatusIcon(active: Bool) {
        guard let button = statusItem?.button else { return }
        button.image = menuBarImage(filled: !active || sg_get_enabled())
        button.title = active ? "" : "!"
        button.imagePosition = active ? .imageOnly : .imageLeading
        button.toolTip = !active ? "BetterSpaces: waiting for Accessibility permission"
            : (sg_get_enabled() ? "BetterSpaces" : "BetterSpaces: paused")
    }

    private func updateStatusDisplay() {
        let running = sg_is_running()
        updateStatusIcon(active: running)
        // A hidden icon still appears while the app can't work, so the "!" is never missed
        statusItem.isVisible = !running || !UserDefaults.standard.bool(forKey: hideIconKey)
        statusMenuItem.title = running
            ? (sg_get_enabled() ? "Active" : "Paused (macOS default switching)")
            : "Waiting for Accessibility permission…"
        updateMenuCheckmarks()
    }

    private func updateMenuCheckmarks() {
        enableItem.state = sg_get_enabled() ? .on : .off
        loginItem.state = SMAppService.mainApp.status == .enabled ? .on : .off
        loggingItem.state = sg_get_logging_enabled() ? .on : .off
        let curMs = Int(round(sg_get_spring_duration() * 1000.0))
        for (ms, speedItem) in speedItems {
            speedItem.state = (ms == curMs) ? .on : .off
        }
    }

    @objc private func toggleEnabled() {
        sg_set_enabled(!sg_get_enabled())
        updateStatusDisplay()
    }

    @objc private func toggleLaunchAtLogin() {
        let service = SMAppService.mainApp
        do {
            if service.status == .enabled {
                try service.unregister()
            } else {
                try service.register()
            }
        } catch {
            let alert = NSAlert()
            alert.messageText = "Couldn't change Launch at Login"
            alert.informativeText = error.localizedDescription
            alert.runModal()
        }
        updateMenuCheckmarks()
    }

    @objc private func hideMenuBarIcon() {
        let alert = NSAlert()
        alert.messageText = "Hide the menu bar icon?"
        alert.informativeText = "BetterSpaces keeps running. To show the icon again, open BetterSpaces from Applications."
        alert.addButton(withTitle: "Hide")
        alert.addButton(withTitle: "Cancel")
        NSApp.activate(ignoringOtherApps: true)
        guard alert.runModal() == .alertFirstButtonReturn else { return }
        UserDefaults.standard.set(true, forKey: hideIconKey)
        updateStatusDisplay()
    }

    @objc private func toggleLogging() {
        sg_set_logging_enabled(!sg_get_logging_enabled())
        updateMenuCheckmarks()
    }

    @objc private func selectSpeed(_ sender: NSMenuItem) {
        sg_set_spring_duration(Double(sender.tag) / 1000.0)
        UserDefaults.standard.set(sender.tag, forKey: durationKey)
        updateMenuCheckmarks()
    }

    @objc private func openAccessibilitySettings() {
        if let url = URL(string: "x-apple.systempreferences:com.apple.preference.security?Privacy_Accessibility") {
            NSWorkspace.shared.open(url)
        }
    }

    @objc private func openLog() {
        NSWorkspace.shared.open(logURL)
    }

    @objc private func quitApp() {
        NSApp.terminate(nil)
    }
}

extension AppDelegate: NSMenuDelegate {
    // Launch at Login can also be changed in System Settings, so re-read it each time
    func menuWillOpen(_ menu: NSMenu) {
        updateMenuCheckmarks()
    }
}

MainActor.assumeIsolated {
    let app = NSApplication.shared
    app.setActivationPolicy(.accessory)
    let delegate = AppDelegate()
    app.delegate = delegate
    app.run()
}
