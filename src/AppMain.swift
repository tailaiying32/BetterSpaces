import AppKit
import ApplicationServices
import ServiceManagement

@MainActor
final class AppDelegate: NSObject, NSApplicationDelegate {
    private var statusItem: NSStatusItem!
    private var statusMenuItem: NSMenuItem!
    private var enableItem: NSMenuItem!
    private var loginItem: NSMenuItem!
    private var loggingItem: NSMenuItem!
    private var speedItems: [Int: NSMenuItem] = [:]
    private var spaceObserver: Any?
    private var retryTimer: Timer?

    private let durationKey = "glideDurationMs"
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

    // "⇄!" waiting for permission, "⇄" active, "⇄·" paused
    private func updateStatusIcon(active: Bool) {
        guard let button = statusItem?.button else { return }
        if !active {
            button.title = "⇄!"
        } else {
            button.title = sg_get_enabled() ? "⇄" : "⇄·"
        }
    }

    private func updateStatusDisplay() {
        let running = sg_is_running()
        updateStatusIcon(active: running)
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
