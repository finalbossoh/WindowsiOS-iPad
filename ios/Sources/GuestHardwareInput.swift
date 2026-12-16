// SPDX-License-Identifier: GPL-2.0-or-later
import GameController
import UIKit

@MainActor
final class GuestHardwareInput {
    static let shared = GuestHardwareInput()

    private weak var canvas: MetalCanvasUIView?
    private var keyboard: GCKeyboard?
    private var heldKeys = Set<UInt8>()
    private var mice: [ObjectIdentifier: GCMouse] = [:]
    private var buttons: [ObjectIdentifier: UInt8] = [:]
    private var wheelRemainder: [ObjectIdentifier: Float] = [:]
    private var mouseInside = false
    private var observers: [NSObjectProtocol] = []

    private init() {
        let center = NotificationCenter.default
        let connections: [Notification.Name] = [
            .GCKeyboardDidConnect, .GCKeyboardDidDisconnect,
            .GCMouseDidConnect, .GCMouseDidDisconnect,
            UIApplication.didBecomeActiveNotification,
        ]
        for name in connections {
            observers.append(center.addObserver(forName: name, object: nil, queue: .main) { [weak self] note in
                MainActor.assumeIsolated {
                    guard let self else { return }
                    if note.name == .GCKeyboardDidDisconnect {
                        self.releaseKeys()
                    }
                    self.refreshDevices()
                }
            })
        }
        observers.append(center.addObserver(forName: UIApplication.willResignActiveNotification,
                                            object: nil, queue: .main) { [weak self] _ in
            MainActor.assumeIsolated { self?.releaseInput() }
        })
        observers.append(center.addObserver(forName: UIWindow.didResignKeyNotification,
                                            object: nil, queue: .main) { [weak self] note in
            MainActor.assumeIsolated {
                guard let self, let window = note.object as? UIWindow, self.canvas?.window === window else { return }
                self.releaseInput()
            }
        })
    }

    func activate(_ view: MetalCanvasUIView) {
        guard canvas !== view else { return }
        releaseInput()
        canvas = view
        refreshDevices()
    }

    func deactivate(_ view: MetalCanvasUIView) {
        guard canvas === view else { return }
        releaseInput()
        canvas = nil
        refreshDevices()
    }

    private var activeCanvas: MetalCanvasUIView? {
        guard let canvas, canvas.window?.isKeyWindow == true,
              UIApplication.shared.applicationState == .active else { return nil }
        return canvas
    }

    private func refreshDevices() {
        let connectedKeyboard = canvas == nil ? nil : GCKeyboard.coalesced
        if keyboard !== connectedKeyboard {
            releaseKeys()
            keyboard?.keyboardInput?.keyChangedHandler = nil
            keyboard = connectedKeyboard
            keyboard?.handlerQueue = .main
            keyboard?.keyboardInput?.keyChangedHandler = { [weak self] input, _, code, down in
                MainActor.assumeIsolated {
                    guard let self, self.keyboard?.keyboardInput === input,
                          let usage = UInt8(exactly: code.rawValue) else { return }
                    self.sendKey(usage, down: down)
                }
            }
        }
        let connected = canvas == nil ? [] : GCMouse.mice()
        let ids = Set(connected.map { ObjectIdentifier($0) })
        for id in mice.keys.filter({ !ids.contains($0) }) {
            detachMouse(id)
        }
        for mouse in connected where mice[ObjectIdentifier(mouse)] == nil {
            attachMouse(mouse)
        }
    }

    func handleUIKitKey(_ usage: UInt8, down: Bool, in view: MetalCanvasUIView) {
        guard activeCanvas === view, keyboard?.keyboardInput == nil else { return }
        sendKey(usage, down: down)
    }

    private func sendKey(_ usage: UInt8, down: Bool) {
        guard let view = activeCanvas, (0x04...0xe7).contains(usage) else { return }
        let control = heldKeys.contains(0xe0) || heldKeys.contains(0xe4)
        let alt = heldKeys.contains(0xe2) || heldKeys.contains(0xe6)
        if down && usage == 0x29 && control && alt {
            releaseInput()
            view.onControlsShortcut?()
        } else if down {
            if heldKeys.insert(usage).inserted {
                WinIOSBridge.shared.sendKeyHid(usage, down: true)
            }
        } else if heldKeys.remove(usage) != nil {
            WinIOSBridge.shared.sendKeyHid(usage, down: false)
        }
    }

    func movePointer(in view: MetalCanvasUIView, x: Double, y: Double, inside: Bool) {
        guard activeCanvas === view else { return }
        mouseInside = inside
        let pointer = PointerController.shared
        guard inside || !buttons.isEmpty, pointer.cursorX != x || pointer.cursorY != y else { return }
        pointer.moveAbsolute(x: x, y: y)
    }

    func pointerLeft(_ view: MetalCanvasUIView) {
        if canvas === view { mouseInside = false }
    }

    private func attachMouse(_ mouse: GCMouse) {
        guard let input = mouse.mouseInput else { return }
        let id = ObjectIdentifier(mouse)
        mice[id] = mouse
        mouse.handlerQueue = .main
        let bindings: [(GCControllerButtonInput?, UInt8)] = [
            (input.leftButton, 1), (input.rightButton, 2), (input.middleButton, 4),
        ]
        for (element, mask) in bindings {
            element?.pressedChangedHandler = { [weak self] _, _, down in
                MainActor.assumeIsolated { self?.handleButton(id, mask: mask, down: down) }
            }
        }
        // GameController reports iPad vertical wheel input on the first axis.
        input.scroll.xAxis.valueChangedHandler = { [weak self] _, vertical in
            MainActor.assumeIsolated { self?.handleWheel(id, vertical: vertical) }
        }
    }

    private func detachMouse(_ id: ObjectIdentifier) {
        let input = mice.removeValue(forKey: id)?.mouseInput
        input?.leftButton.pressedChangedHandler = nil
        input?.rightButton?.pressedChangedHandler = nil
        input?.middleButton?.pressedChangedHandler = nil
        input?.scroll.xAxis.valueChangedHandler = nil
        wheelRemainder.removeValue(forKey: id)
        if buttons.removeValue(forKey: id) != nil { sendButtons() }
    }

    private func handleButton(_ id: ObjectIdentifier, mask: UInt8, down: Bool) {
        guard activeCanvas != nil, mice[id] != nil, !down || mouseInside else { return }
        let old = buttons[id, default: 0]
        let updated = down ? old | mask : old & ~mask
        guard updated != old else { return }
        buttons[id] = updated == 0 ? nil : updated
        sendButtons()
    }

    private func handleWheel(_ id: ObjectIdentifier, vertical: Float) {
        guard activeCanvas != nil, mice[id] != nil, mouseInside, vertical.isFinite else { return }
        let delta = max(-127, min(127, wheelRemainder[id, default: 0] - vertical))
        let steps = delta.rounded(.towardZero)
        wheelRemainder[id] = delta - steps
        PointerController.shared.scroll(steps: Int8(steps))
    }

    private func sendButtons() {
        PointerController.shared.setHardwareButtons(buttons.values.reduce(0, |))
    }

    private func releaseKeys() {
        for usage in heldKeys {
            WinIOSBridge.shared.sendKeyHid(usage, down: false)
        }
        heldKeys.removeAll()
    }

    private func releaseInput() {
        releaseKeys()
        buttons.removeAll()
        wheelRemainder.removeAll()
        mouseInside = false
        sendButtons()
    }
}
