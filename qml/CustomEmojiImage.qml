import QtQuick
import MatrixClient

// A pack image (MSC2545) drawn from its thumbnail, and animated under
// MotionPolicy. The motion file comes from the bridge's motion probe, which
// writes one only for a sniffed animation within the avatar pixel cap, so SVG
// or a lying mimetype never reaches the AnimatedImage.
Item {
    id: emoji

    property string mxc: ""
    property int edge: 64
    property bool retained: true
    property bool onScreen: true
    property bool hovered: false
    // A picker or popup the user is looking at outranks passive rows for a
    // motion slot.
    property bool prominent: false
    property bool stillCache: false

    // Typeof-guarded and re-resolved at completion, as in Avatar.qml: a
    // delegate built synchronously can see `app` undefined on its first lookup.
    property var bridge: (typeof app !== "undefined" && app && app.mediaBridge)
                         ? app.mediaBridge : null
    readonly property bool _usable: mxc.indexOf("mxc://") === 0 && mxc.length > 6
                                    && !!bridge && bridge.supported === true
    readonly property var _window: emoji.Window.window
    readonly property bool _windowShown:
        emoji.Window.visibility !== Window.Minimized
        && emoji.Window.visibility !== Window.Hidden
    property Item _viewport: null
    property bool _inViewport: false
    function _findViewport() {
        for (var p = emoji.parent; p; p = p.parent) {
            if (p.contentY !== undefined && p.flickableDirection !== undefined)
                return p
        }
        return null
    }
    function _checkViewport() {
        var f = _viewport || _findViewport()
        if (f !== _viewport)
            _viewport = f
        if (!f) {
            _inViewport = true
            return
        }
        if (width <= 0 || height <= 0) {
            _inViewport = false
            return
        }
        var r = emoji.mapToItem(f, 0, 0, width, height)
        _inViewport = r.x + r.width > 0 && r.x < f.width
                      && r.y + r.height > 0 && r.y < f.height
    }
    onParentChanged: {
        _viewport = _findViewport()
        if (motionEligible)
            viewportSettle.restart()
    }
    on_WindowChanged: {
        _viewport = _findViewport()
        if (motionEligible)
            _checkViewport()
    }
    onWidthChanged: if (motionEligible && _viewport) viewportSettle.restart()
    onHeightChanged: if (motionEligible && _viewport) viewportSettle.restart()
    onOnScreenChanged: if (motionEligible && _viewport) viewportSettle.restart()
    onVisibleChanged: if (motionEligible && _viewport && visible) viewportSettle.restart()
    readonly property bool motionEligible:
        _usable && retained && onScreen && visible && _windowShown
        && MotionPolicy.plays(hovered)
    onMotionEligibleChanged: {
        if (motionEligible) {
            _checkViewport()
        } else {
            viewportSettle.stop()
            _inViewport = false
        }
    }
    Connections {
        target: emoji._viewport
        enabled: emoji.motionEligible
        function onContentYChanged() { viewportSettle.restart() }
        function onContentXChanged() { viewportSettle.restart() }
        function onContentHeightChanged() { viewportSettle.restart() }
        function onContentWidthChanged() { viewportSettle.restart() }
        function onHeightChanged() { viewportSettle.restart() }
        function onWidthChanged() { viewportSettle.restart() }
    }
    Timer {
        id: viewportSettle
        interval: 120
        onTriggered: if (emoji.motionEligible) emoji._checkViewport()
    }

    readonly property bool wantsMotion: motionEligible && _inViewport
    property int _stillTick: 0
    property int _motionTick: 0
    property bool _motionFailed: false
    property bool _motionRetried: false
    property bool _motionReloading: false
    readonly property string motionSource: {
        var _ = _motionTick
        return (wantsMotion && !_motionFailed)
            ? bridge.avatarAnimationSource(mxc, true) : ""
    }
    property bool _slotHeld: false
    readonly property bool animating:
        motion.item !== null && motion.item.status === AnimatedImage.Ready

    function _syncSlot() {
        if (!bridge)
            return
        var want = motionSource !== "" && !_motionFailed
        if (want)
            _slotHeld = bridge.claimMotionSlot(emoji, prominent || hovered, mxc)
        else if (_slotHeld) {
            _slotHeld = false
            bridge.releaseMotionSlot(emoji)
        }
    }
    onMotionSourceChanged: _syncSlot()
    onHoveredChanged: {
        if (hovered && motionEligible)
            _checkViewport()
        _syncSlot()
    }
    onProminentChanged: _syncSlot()
    onMxcChanged: {
        motionErrorLater.stop()
        motionStalledLater.stop()
        _motionFailed = false
        _motionRetried = false
        _motionReloading = false
        _syncSlot()
    }
    Component.onCompleted: {
        if (!bridge && typeof app !== "undefined" && app && app.mediaBridge)
            bridge = app.mediaBridge
        _viewport = _findViewport()
        if (motionEligible)
            _checkViewport()
        _syncSlot()
    }
    Component.onDestruction: if (_slotHeld && bridge) bridge.releaseMotionSlot(emoji)

    // Deferred so handling an error tears down the Loader outside its signal.
    Timer {
        id: motionErrorLater
        interval: 0
        onTriggered: {
            if (!emoji._motionRetried) {
                emoji._motionRetried = true
                emoji._motionReloading = true
                emoji._motionTick++
                emoji._motionReloading = false
            } else {
                emoji._motionFailed = true
                emoji._syncSlot()
            }
        }
    }
    Timer {
        id: motionStalledLater
        interval: 0
        onTriggered: {
            if (emoji.wantsMotion && !emoji._motionFailed)
                emoji._motionTick++
        }
    }

    Image {
        id: still
        objectName: "customEmojiStill"
        anchors.fill: parent
        visible: !emoji.animating
        fillMode: Image.PreserveAspectFit
        asynchronous: true
        cache: emoji.stillCache
        sourceSize.width: emoji.edge
        sourceSize.height: emoji.edge
        source: {
            var _ = emoji._stillTick
            return emoji._usable && emoji.retained
                ? emoji.bridge.mxcImageSource(emoji.mxc, emoji.edge) : ""
        }
    }

    Loader {
        id: motion
        anchors.fill: parent
        active: emoji._slotHeld && emoji.motionSource !== ""
                && !emoji._motionFailed && !emoji._motionReloading
        sourceComponent: AnimatedImage {
            id: motionImage
            objectName: "customEmojiAnimatedImage"
            source: emoji.motionSource
            onSourceChanged: motionImage.playing = true
            onPlayingChanged: {
                if (!motionImage.playing && !motionImage.paused
                    && motionImage.status === AnimatedImage.Ready)
                    motionStalledLater.restart()
            }
            onStatusChanged: {
                if (status === AnimatedImage.Error)
                    motionErrorLater.restart()
            }
            fillMode: Image.PreserveAspectFit
            asynchronous: true
            cache: false
            playing: true
            paused: MotionPolicy.suspended
            smooth: true
            AnimationFileHold {}
        }
    }

    Connections {
        target: emoji.bridge
        enabled: emoji._usable
        ignoreUnknownSignals: true
        function onMediaCached(cacheKey) {
            if (cacheKey.endsWith(":" + emoji.mxc) && !cacheKey.startsWith("motion:"))
                emoji._stillTick++
        }
        function onAnimatedMediaReady(cacheKey) {
            if (cacheKey === "motion:" + emoji.mxc)
                emoji._motionTick++
        }
        function onMotionSlotFreed() {
            if (!emoji._slotHeld && emoji.motionSource !== "")
                emoji._syncSlot()
        }
    }
}
