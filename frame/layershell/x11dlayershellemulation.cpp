// SPDX-FileCopyrightText: 2023 - 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "dsglobal.h"
#include "dlayershellwindow.h"
#include "x11dlayershellemulation.h"

#include <QGuiApplication>
#include <QLoggingCategory>
#include <QMargins>
#include <QPlatformSurfaceEvent>
#include <QScreen>

#include <private/qhighdpiscaling_p.h>
#include <qpa/qplatformwindow.h>
#include <qpa/qplatformwindow_p.h>

#include <xcb/xcb.h>
#include <xcb/xcb_ewmh.h>
#include <xcb/xcb_icccm.h>
#include <xcb/shape.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>

DS_BEGIN_NAMESPACE

Q_LOGGING_CATEGORY(layershell, "org.deepin.dde.shell.layershell")

namespace {

enum LayerShellAtom {
    Supported, Capability, Anchors, Margins, Output, Utf8, Top, Bottom, Left, Right,
};

xcb_connection_t *x11Connection()
{
    return qGuiApp->nativeInterface<QNativeInterface::QX11Application>()->connection();
}

const auto &layerShellAtoms()
{
    static const auto atoms = [] {
        constexpr std::array names{
            "_NET_SUPPORTED", "_DEEPIN_WM_LAYER_SHELL", "_DEEPIN_WM_LAYER_SHELL_ANCHORS",
            "_DEEPIN_WM_LAYER_SHELL_MARGINS", "_DEEPIN_WM_LAYER_SHELL_OUTPUT", "UTF8_STRING",
            "_DEEPIN_WM_ANCHORS_TOP", "_DEEPIN_WM_ANCHORS_BOTTOM", "_DEEPIN_WM_ANCHORS_LEFT",
            "_DEEPIN_WM_ANCHORS_RIGHT",
        };
        auto *connection = x11Connection();
        std::array<xcb_intern_atom_cookie_t, names.size()> cookies;
        for (size_t i = 0; i < names.size(); ++i) {
            cookies[i] = xcb_intern_atom(connection, false, std::strlen(names[i]), names[i]);
        }
        std::array<xcb_atom_t, names.size()> result{};
        for (size_t i = 0; i < names.size(); ++i) {
            const std::unique_ptr<xcb_intern_atom_reply_t, decltype(&std::free)> reply(
                xcb_intern_atom_reply(connection, cookies[i], nullptr), &std::free);
            if (reply) {
                result[i] = reply->atom;
            }
        }
        return result;
    }();
    return atoms;
}

} // namespace

static void setSkipSwitcher(QWindow *window)
{
    if (!window || !window->isVisible()) {
        return;
    }

    auto *x11Application = qGuiApp->nativeInterface<QNativeInterface::QX11Application>();
    if (!x11Application || !window->handle()) {
        qCDebug(layershell) << "Cannot set SkipSwitcher before an X11 window handle is available";
        return;
    }

    auto *connection = x11Application->connection();
    const auto windowId = static_cast<xcb_window_t>(window->winId());
    constexpr char wmStateName[] = "_NET_WM_STATE";
    constexpr char skipSwitcherName[] = "_KDE_NET_WM_STATE_SKIP_SWITCHER";
    const auto wmStateCookie = xcb_intern_atom(connection, false, sizeof(wmStateName) - 1, wmStateName);
    const auto skipSwitcherCookie = xcb_intern_atom(connection, false, sizeof(skipSwitcherName) - 1, skipSwitcherName);

    const std::unique_ptr<xcb_intern_atom_reply_t, decltype(&std::free)> wmState(xcb_intern_atom_reply(connection, wmStateCookie, nullptr), &std::free);
    const std::unique_ptr<xcb_intern_atom_reply_t, decltype(&std::free)> skipSwitcher(xcb_intern_atom_reply(connection, skipSwitcherCookie, nullptr),
                                                                                      &std::free);
    if (!wmState || !skipSwitcher) {
        qCWarning(layershell) << "Failed to resolve SkipSwitcher atoms for window" << windowId;
        return;
    }

    const auto stateCookie = xcb_get_property(connection, false, windowId, wmState->atom, XCB_ATOM_ATOM, 0, 1024);
    const std::unique_ptr<xcb_get_property_reply_t, decltype(&std::free)> state(xcb_get_property_reply(connection, stateCookie, nullptr), &std::free);
    if (!state) {
        qCWarning(layershell) << "Failed to read _NET_WM_STATE for window" << windowId;
        return;
    }
    if (state->type == XCB_ATOM_ATOM && state->format == 32) {
        const auto *atoms = static_cast<const xcb_atom_t *>(xcb_get_property_value(state.get()));
        if (std::find(atoms, atoms + state->value_len, skipSwitcher->atom) != atoms + state->value_len) {
            return;
        }
    }

    const auto appendCookie = xcb_change_property_checked(connection, XCB_PROP_MODE_APPEND, windowId, wmState->atom, XCB_ATOM_ATOM, 32, 1, &skipSwitcher->atom);
    const std::unique_ptr<xcb_generic_error_t, decltype(&std::free)> error(xcb_request_check(connection, appendCookie), &std::free);
    if (error) {
        qCWarning(layershell) << "Failed to append SkipSwitcher for window" << windowId << "X11 error:" << error->error_code;
        return;
    }
    qCDebug(layershell) << "Appended SkipSwitcher to _NET_WM_STATE for window" << windowId;
}

LayerShellEmulation::LayerShellEmulation(QWindow* window, QObject *parent)
    : QObject(parent)
    , m_window(window)
    , m_dlayerShellWindow(DLayerShellWindow::get(m_window))
{
    m_window->installEventFilter(this);
    qGuiApp->installNativeEventFilter(this);
    watchWindowManager();

    onLayerChanged();
    connect(m_dlayerShellWindow, &DLayerShellWindow::layerChanged, this, &LayerShellEmulation::onLayerChanged);
    connect(m_dlayerShellWindow, &DLayerShellWindow::anchorsChanged, this, &LayerShellEmulation::updateLayout);
    connect(m_dlayerShellWindow, &DLayerShellWindow::marginsChanged, this, &LayerShellEmulation::updateLayout);
    connect(m_dlayerShellWindow, &DLayerShellWindow::geometryHintsChanged, this, [this] {
        if (m_layoutWindow) {
            updatePreferredSize();
        } else {
            applyLocalGeometry();
        }
    });

    onExclusionZoneChanged();
    m_exclusionZoneChangedTimer.setSingleShot(true);
    m_exclusionZoneChangedTimer.setInterval(100);
    connect(&m_exclusionZoneChangedTimer, &QTimer::timeout, this, &LayerShellEmulation::onExclusionZoneChanged);
    connect(m_dlayerShellWindow, &DLayerShellWindow::anchorsChanged, &m_exclusionZoneChangedTimer, static_cast<void (QTimer::*)()>(&QTimer::start));
    connect(m_dlayerShellWindow, &DLayerShellWindow::exclusionZoneChanged, &m_exclusionZoneChangedTimer, static_cast<void (QTimer::*)()>(&QTimer::start));

    const auto updateLocalGeometry = [this] { applyLocalGeometry(); };
    // qml height or width may update later, need to update anchor postion and exclusion zone
    connect(m_window, &QWindow::widthChanged, &m_exclusionZoneChangedTimer, static_cast<void (QTimer::*)()>(&QTimer::start));
    connect(m_window, &QWindow::widthChanged, this, updateLocalGeometry);
    connect(m_window, &QWindow::heightChanged, &m_exclusionZoneChangedTimer, static_cast<void (QTimer::*)()>(&QTimer::start));
    connect(m_window, &QWindow::heightChanged, this, updateLocalGeometry);
    connect(m_window, &QWindow::xChanged, this, updateLocalGeometry);
    connect(m_window, &QWindow::yChanged, this, updateLocalGeometry);

    const auto watchScreenGeometry = [this, updateLocalGeometry](const QScreen *screen) {
        connect(screen, &QScreen::geometryChanged, this, updateLocalGeometry);
        connect(screen, &QScreen::geometryChanged, &m_exclusionZoneChangedTimer, static_cast<void (QTimer::*)()>(&QTimer::start));
    };
    for (auto *screen : qApp->screens()) {
        watchScreenGeometry(screen);
    }
    connect(qApp, &QGuiApplication::screenAdded, this, [this, watchScreenGeometry](QScreen *screen) {
        watchScreenGeometry(screen);
        m_exclusionZoneChangedTimer.start();
    });
    connect(qApp, &QGuiApplication::primaryScreenChanged, &m_exclusionZoneChangedTimer, static_cast<void (QTimer::*)()>(&QTimer::start));
    const auto useScreen = [this](QScreen *screen) {
        m_layoutScreen = screen;
        updateLayout();
        m_exclusionZoneChangedTimer.start();
    };
    connect(m_dlayerShellWindow, &DLayerShellWindow::screenRequested, this, useScreen);
    connect(m_window, &QWindow::screenChanged, this, [this, useScreen](QScreen *screen) {
        // QPA also reports the screen at the window's coordinates after ConfigureNotify.
        // A mapped layer keeps its output until the client chooses another or it is removed.
        if (!m_layoutScreen || !qGuiApp->screens().contains(m_layoutScreen) || !m_window->isVisible()) {
            useScreen(screen);
        } else {
            m_exclusionZoneChangedTimer.start();
        }
    });

    connect(qApp, &QGuiApplication::screenRemoved, this, [this, useScreen](QScreen *removed) {
        if (m_layoutScreen == removed) {
            auto *screen = m_window->screen();
            useScreen(qGuiApp->screens().contains(screen) ? screen : qGuiApp->primaryScreen());
        } else {
            m_exclusionZoneChangedTimer.start();
        }
    });

    onScopeChanged();
    connect(m_dlayerShellWindow, &DLayerShellWindow::scopeChanged, this, &LayerShellEmulation::onScopeChanged);

    onInputRegionChanged();
    connect(m_dlayerShellWindow, &DLayerShellWindow::inputRegionChanged, this, &LayerShellEmulation::onInputRegionChanged);

    // connect(m_dlayerShellWindow, &DS_NAMESPACE::DLayerShellWindow::keyboardInteractivityChanged, this, &LayerShellEmulation::onKeyboardInteractivityChanged);
    // KWin clears _NET_WM_STATE on withdrawal. Qt emits visibleChanged
    // before mapping the window, so restore the hint on the next show.
    connect(window, &QWindow::visibleChanged, this, [window] {
        setSkipSwitcher(window);
    });
    setSkipSwitcher(window);
}

/**
  * https://specifications.freedesktop.org/wm-spec/wm-spec-1.4.html#STACKINGORDER
  * the following layered stacking order is recommended, from the bottom
  * _NET_WM_TYPE_DESKTOP
  * _NET_WM_STATE_BELOW
  * windows not belonging in any other layer
  * _NET_WM_TYPE_DOCK (unless they have state _NET_WM_TYPE_BELOW) and windows having state _NET_WM_STATE_ABOVE
  * focused windows having state _NET_WM_STATE_FULLSCREEN
  */
void LayerShellEmulation::onLayerChanged()
{
    const auto layer = m_dlayerShellWindow->layer();
    auto flags = m_window->flags();
    flags.setFlag(Qt::WindowStaysOnBottomHint, layer == DLayerShellWindow::LayerButtom);
    if (flags != m_window->flags()) {
        m_window->setFlags(flags);
    }
    auto *xcbWindow = dynamic_cast<QNativeInterface::Private::QXcbWindow *>(m_window->handle());
    if (!xcbWindow) {
        return;
    }
    switch (layer) {
        case DLayerShellWindow::LayerBackground: {
            xcbWindow->setWindowType(QNativeInterface::Private::QXcbWindow::Desktop);
            break;
        }
        case DLayerShellWindow::LayerButtom: {
            //use Normal type will influenced by exclusionZone
            xcbWindow->setWindowType(QNativeInterface::Private::QXcbWindow::Normal);
            break;
        }
        case DLayerShellWindow::LayerTop: {
            xcbWindow->setWindowType(QNativeInterface::Private::QXcbWindow::Dock);
            break;
        }
        case DLayerShellWindow::LayerOverlay: {
            // on deepin Notification will be influenced by exclusionZone,
            // while plasma works all right, maybe deepin kwin bug?
            // FIXME: fix above
            xcbWindow->setWindowType(QNativeInterface::Private::QXcbWindow::Notification);
            break;
        }
    }
    updateLayout();
}

bool LayerShellEmulation::eventFilter(QObject *watched, QEvent *event)
{
    if (event->type() == QEvent::PlatformSurface) {
        const auto *surfaceEvent = static_cast<QPlatformSurfaceEvent *>(event);
        if (surfaceEvent->surfaceEventType() == QPlatformSurfaceEvent::SurfaceCreated) {
            watchWindowManager();
            onLayerChanged();
            onScopeChanged();
            onInputRegionChanged();
            m_exclusionZoneChangedTimer.start();
        } else {
            m_root = XCB_WINDOW_NONE;
            m_windowManagerSupportsLayout = false;
            m_layoutWindow = XCB_WINDOW_NONE;
        }
    }
#if QT_VERSION >= QT_VERSION_CHECK(6, 6, 0)
    if (event->type() == QEvent::DevicePixelRatioChange && m_layoutWindow) {
        updateLayout();
    }
#endif
    return QObject::eventFilter(watched, event);
}

bool LayerShellEmulation::nativeEventFilter(const QByteArray &eventType, void *message, qintptr *)
{
    if (eventType != "xcb_generic_event_t") {
        return false;
    }

    const auto response = static_cast<const xcb_generic_event_t *>(message)->response_type & 0x7f;
    if (response == XCB_PROPERTY_NOTIFY) {
        const auto *event = static_cast<const xcb_property_notify_event_t *>(message);
        if (m_root && event->window == m_root && event->atom == layerShellAtoms()[Supported]) {
            const bool wasSupported = m_windowManagerSupportsLayout;
            watchWindowManager();
            if (m_windowManagerSupportsLayout != wasSupported) {
                updateLayout();
            }
        }
    } else if (response == XCB_MAP_NOTIFY && !m_layoutWindow && m_window->handle()
        && m_dlayerShellWindow->layer() == DLayerShellWindow::LayerBackground) {
        const xcb_window_t mapped = static_cast<const xcb_map_notify_event_t *>(message)->window;
        if (mapped == m_window->handle()->winId()) {
            QMetaObject::invokeMethod(this, [this, mapped] {
                if (m_window->handle() && m_window->handle()->winId() == mapped
                    && m_dlayerShellWindow->layer() == DLayerShellWindow::LayerBackground) {
                    applyLocalGeometry(true);
                }
            }, Qt::QueuedConnection);
        }
    }
    return false;
}

void LayerShellEmulation::watchWindowManager()
{
    auto *connection = x11Connection();
    if (!m_root) {
        const std::unique_ptr<xcb_get_geometry_reply_t, decltype(&std::free)> geometry(
            xcb_get_geometry_reply(connection, xcb_get_geometry(connection, m_window->winId()), nullptr), &std::free);
        if (!geometry) {
            return;
        }
        m_root = geometry->root;
        const std::unique_ptr<xcb_get_window_attributes_reply_t, decltype(&std::free)> attributes(
            xcb_get_window_attributes_reply(connection, xcb_get_window_attributes(connection, m_root), nullptr), &std::free);
        if (attributes && !(attributes->your_event_mask & XCB_EVENT_MASK_PROPERTY_CHANGE)) {
            const uint32_t events = attributes->your_event_mask | XCB_EVENT_MASK_PROPERTY_CHANGE;
            xcb_change_window_attributes(connection, m_root, XCB_CW_EVENT_MASK, &events);
        }
    }
    const auto &atoms = layerShellAtoms();
    const std::unique_ptr<xcb_get_property_reply_t, decltype(&std::free)> supported(
        xcb_get_property_reply(connection,
                               xcb_get_property(connection, false, m_root, atoms[Supported], XCB_ATOM_ATOM, 0, 4096),
                               nullptr),
        &std::free);
    m_windowManagerSupportsLayout = false;
    if (supported && supported->type == XCB_ATOM_ATOM && supported->format == 32 && supported->value_len) {
        const auto *values = static_cast<const xcb_atom_t *>(xcb_get_property_value(supported.get()));
        m_windowManagerSupportsLayout = std::find(values, values + supported->value_len, atoms[Capability])
            != values + supported->value_len;
    }
}

void LayerShellEmulation::updateLayout()
{
    if (!m_window->handle()) {
        return;
    }
    auto *screen = m_layoutScreen ? m_layoutScreen.data() : m_window->screen();
    const QByteArray output = screen ? screen->name().toUtf8() : QByteArray();
    const bool useWindowManager = m_windowManagerSupportsLayout && !output.isEmpty()
        && m_dlayerShellWindow->layer() == DLayerShellWindow::LayerBackground
        && !m_window->flags().testFlag(Qt::BypassWindowManagerHint);
    if (!useWindowManager) {
        if (m_layoutWindow) {
            const auto &atoms = layerShellAtoms();
            for (auto property : {Anchors, Margins, Output}) {
                xcb_delete_property(x11Connection(), m_layoutWindow, atoms[property]);
            }
            xcb_flush(x11Connection());
            m_layoutWindow = XCB_WINDOW_NONE;
        }
        m_layoutScreen.clear();
        applyLocalGeometry();
        return;
    }

    using Shell = DLayerShellWindow;
    const auto &atoms = layerShellAtoms();
    const auto anchors = m_dlayerShellWindow->anchors();
    const auto scale = screen->devicePixelRatio();
    std::array<xcb_atom_t, 4> edges;
    std::array<int32_t, 4> margins;
    uint32_t count = 0;
    const auto append = [&](Shell::Anchor edge, LayerShellAtom atom, int margin) {
        if (anchors.testFlag(edge)) {
            edges[count] = atoms[atom];
            margins[count] = std::clamp(qRound64(margin * scale), qint64(std::numeric_limits<int32_t>::min()),
                                        qint64(std::numeric_limits<int32_t>::max()));
            ++count;
        }
    };
    append(Shell::AnchorTop, Top, m_dlayerShellWindow->topMargin());
    append(Shell::AnchorRight, Right, m_dlayerShellWindow->rightMargin());
    append(Shell::AnchorBottom, Bottom, m_dlayerShellWindow->bottomMargin());
    append(Shell::AnchorLeft, Left, m_dlayerShellWindow->leftMargin());

    m_layoutScreen = screen;
    m_layoutWindow = m_window->winId();
    auto *connection = x11Connection();
    xcb_change_property(connection, XCB_PROP_MODE_REPLACE, m_layoutWindow, atoms[Output], atoms[Utf8], 8,
                        output.size(), output.constData());
    xcb_change_property(connection, XCB_PROP_MODE_REPLACE, m_layoutWindow, atoms[Margins], XCB_ATOM_INTEGER, 32,
                        count, margins.data());
    xcb_change_property(connection, XCB_PROP_MODE_REPLACE, m_layoutWindow, atoms[Anchors], XCB_ATOM_ATOM, 32,
                        count, edges.data());
    xcb_flush(connection);
    updatePreferredSize();
}

void LayerShellEmulation::updatePreferredSize()
{
    using Shell = DLayerShellWindow;
    const auto anchors = m_dlayerShellWindow->anchors();
    QSize size = m_window->size();
    if (m_dlayerShellWindow->preferredWidth() > 0 && !anchors.testFlags({Shell::AnchorLeft, Shell::AnchorRight})) {
        size.setWidth(m_dlayerShellWindow->preferredWidth());
    }
    if (m_dlayerShellWindow->preferredHeight() > 0 && !anchors.testFlags({Shell::AnchorTop, Shell::AnchorBottom})) {
        size.setHeight(m_dlayerShellWindow->preferredHeight());
    }
    if (size != m_window->size()) {
        m_window->resize(size);
    }
}

void LayerShellEmulation::applyLocalGeometry(bool mapped)
{
    if (m_layoutWindow || !m_window->handle()) {
        return;
    }
    auto anchors = m_dlayerShellWindow->anchors();
    auto screen = m_window->screen();
    if (!screen) {
        return;
    }

    int targetWidth = m_window->width();
    int targetHeight = m_window->height();
    if (m_dlayerShellWindow->preferredWidth() > 0) {
        targetWidth = m_dlayerShellWindow->preferredWidth();
    }
    if (m_dlayerShellWindow->preferredHeight() > 0) {
        targetHeight = m_dlayerShellWindow->preferredHeight();
    }

    auto screenRect = screen->geometry();
    auto x = screenRect.left() + (screenRect.width() - targetWidth) / 2;
    auto y = screenRect.top() + (screenRect.height() - targetHeight) / 2;
    if (anchors & DLayerShellWindow::AnchorRight) {
        // https://doc.qt.io/qt-6/qrect.html#right
        x = (screen->geometry().right() + 1 - targetWidth - m_dlayerShellWindow->rightMargin());
    }

    if (anchors & DLayerShellWindow::AnchorBottom) {
        // https://doc.qt.io/qt-6/qrect.html#bottom
        y = (screen->geometry().bottom() + 1 - targetHeight - m_dlayerShellWindow->bottomMargin());
    }
    if (anchors & DLayerShellWindow::AnchorLeft) {
        x = (screen->geometry().left() + m_dlayerShellWindow->leftMargin());
    }
    if (anchors & DLayerShellWindow::AnchorTop) {
        y = (screen->geometry().top() + m_dlayerShellWindow->topMargin());
    }

    QRect rect(x, y, targetWidth, targetHeight);

    const bool horizontallyConstrained = anchors.testFlags({DLayerShellWindow::AnchorLeft, DLayerShellWindow::AnchorRight});
    const bool verticallyConstrained = anchors.testFlags({DLayerShellWindow::AnchorTop, DLayerShellWindow::AnchorBottom});

    if (horizontallyConstrained) {
        rect.setX(screen->geometry().left() + m_dlayerShellWindow->leftMargin());
        rect.setWidth(screen->geometry().width() - m_dlayerShellWindow->leftMargin() - m_dlayerShellWindow->rightMargin());
    }
    if (verticallyConstrained) {
        rect.setY(screen->geometry().top() + m_dlayerShellWindow->topMargin());
        rect.setHeight(screen->geometry().height() - m_dlayerShellWindow->topMargin() - m_dlayerShellWindow->bottomMargin());
    }

    // Qt moves a window to the screen holding its center, re-entering here with that screen's origin forever;
    // keep the center on this screen but preserve intentional partial overlap (e.g. notifications avoiding the dock).
    const auto keepOnScreen = [](int pos, int size, int screenStart, int screenSize) {
        if (size > screenSize) {
            return screenStart + (screenSize - size) / 2;
        }
        return qBound(screenStart, pos, screenStart + screenSize - size);
    };
    const QPoint center = rect.center();
    if (center.x() < screenRect.left() || center.x() > screenRect.right()) {
        rect.moveLeft(keepOnScreen(rect.left(), rect.width(), screenRect.left(), screenRect.width()));
    }
    if (center.y() < screenRect.top() || center.y() > screenRect.bottom()) {
        rect.moveTop(keepOnScreen(rect.top(), rect.height(), screenRect.top(), screenRect.height()));
    }

    if (m_window->geometry() != rect) {
        m_window->setGeometry(rect);
    } else if (mapped) {
        // QWidget can replace the pre-map native geometry while QWindow still holds
        // the desired size. Send it again after the WM has mapped the desktop.
        m_window->handle()->setGeometry(QHighDpi::toNativeWindowGeometry(rect, m_window));
    }
}

/**
  * https://specifications.freedesktop.org/wm-spec/wm-spec-1.4.html#idm45649101327728
  */
void LayerShellEmulation::onExclusionZoneChanged()
{
    // dde-shell issues:379
    QScreen *currentScreen = m_window->screen();
    if (m_dlayerShellWindow->exclusionZone() < 0 || !m_window->handle() || !currentScreen)
        return;
    auto scaleFactor = qGuiApp->devicePixelRatio();
    auto *x11Application = qGuiApp->nativeInterface<QNativeInterface::QX11Application>();
    xcb_ewmh_connection_t ewmh_connection;
    xcb_intern_atom_cookie_t *cookie = xcb_ewmh_init_atoms(x11Application->connection(), &ewmh_connection);
    xcb_ewmh_init_atoms_replies(&ewmh_connection, cookie, NULL);
    xcb_ewmh_wm_strut_partial_t strut_partial;
    memset(&strut_partial, 0, sizeof(xcb_ewmh_wm_strut_partial_t));
    auto anchors = m_dlayerShellWindow->anchors();
    if ((anchors == DLayerShellWindow::AnchorLeft) || (anchors ^ DLayerShellWindow::AnchorLeft) == (DLayerShellWindow::AnchorTop | DLayerShellWindow::AnchorBottom)) {        
        // 计算独占区域：屏幕X坐标 + 任务栏物理宽度
        // 注意：QScreen::geometry().x() 已经是设备无关像素，不需要缩放
        // 只有exclusionZone需要转换为物理像素
        strut_partial.left = static_cast<uint32_t>(currentScreen->geometry().x() + m_dlayerShellWindow->exclusionZone() * scaleFactor);
        strut_partial.left_start_y = static_cast<uint32_t>(m_window->geometry().y());
        strut_partial.left_end_y = static_cast<uint32_t>(m_window->geometry().y() + m_window->geometry().height() * scaleFactor);

        qCDebug(layershell) << "AnchorLeft: screen.x=" << currentScreen->geometry().x() << "exclusionZone=" << m_dlayerShellWindow->exclusionZone()
                            << "result=" << strut_partial.left;
    } else if ((anchors == DLayerShellWindow::AnchorRight) || (anchors ^ DLayerShellWindow::AnchorRight) == (DLayerShellWindow::AnchorTop | DLayerShellWindow::AnchorBottom)) {
        // 找到桌面的最右边界（物理像素）
        // 注意：QScreen::geometry()返回混合坐标系统 - X/Y是物理像素，宽度/高度是逻辑像素
        int desktopRightBoundaryPhysical = 0;
        for (auto screen : qApp->screens()) {
            // 屏幕物理右边界 = X坐标(物理) + 宽度(逻辑) * 缩放系数
            int screenRightPhysical = screen->geometry().x() + static_cast<int>(screen->geometry().width() * scaleFactor);
            if (desktopRightBoundaryPhysical < screenRightPhysical)
                desktopRightBoundaryPhysical = screenRightPhysical;
        }

        // 计算当前屏幕物理右边界
        int currentScreenRightPhysical = currentScreen->geometry().x() + static_cast<int>(currentScreen->geometry().width() * scaleFactor);

        // 计算到桌面右边界的物理距离
        int distanceToDesktopRightPhysical = desktopRightBoundaryPhysical - currentScreenRightPhysical;

        // 独占区域 = 到桌面右边界的物理距离 + 任务栏物理宽度
        strut_partial.right = static_cast<uint32_t>(distanceToDesktopRightPhysical + m_dlayerShellWindow->exclusionZone() * scaleFactor);

        qCDebug(layershell) << "AnchorRight: desktopRightBoundary=" << desktopRightBoundaryPhysical << "currentScreenRight=" << currentScreenRightPhysical
                            << "distance=" << distanceToDesktopRightPhysical << "result=" << strut_partial.right;

        strut_partial.right_start_y = static_cast<uint32_t>(m_window->geometry().y());
        strut_partial.right_end_y = static_cast<uint32_t>(m_window->geometry().y() + m_window->geometry().height() * scaleFactor);
    } else if ((anchors == DLayerShellWindow::AnchorTop) || (anchors ^ DLayerShellWindow::AnchorTop) == (DLayerShellWindow::AnchorLeft | DLayerShellWindow::AnchorRight)) {        
        // 计算独占区域：屏幕Y坐标 + 任务栏物理高度
        // 注意：QScreen::geometry().y() 已经是设备无关像素，不需要缩放
        // 只有exclusionZone需要转换为物理像素
        strut_partial.top = static_cast<uint32_t>(currentScreen->geometry().y() + m_dlayerShellWindow->exclusionZone() * scaleFactor);
        strut_partial.top_start_x = static_cast<uint32_t>(m_window->geometry().x());
        strut_partial.top_end_x = static_cast<uint32_t>(m_window->geometry().x() + m_window->geometry().width() * scaleFactor);

        qCDebug(layershell) << "AnchorTop: screen.y=" << currentScreen->geometry().y() << "exclusionZone=" << m_dlayerShellWindow->exclusionZone()
                            << "result=" << strut_partial.top;
    } else if ((anchors == DLayerShellWindow::AnchorBottom) || (anchors ^ DLayerShellWindow::AnchorBottom) == (DLayerShellWindow::AnchorLeft | DLayerShellWindow::AnchorRight)) {
        // 计算当前屏幕的物理底边界（修正混合坐标系统）
        int currentScreenBottomPhysical = currentScreen->geometry().y() + static_cast<int>(currentScreen->geometry().height() * scaleFactor);

        // 查找紧邻下方的屏幕，支持垂直布局
        // 算法：找到在当前屏幕下方且与当前屏幕水平重叠的屏幕
        int belowScreensHeight = 0;
        QRect currentRect = currentScreen->geometry();
        for (auto screen : qApp->screens()) {
            if (screen == currentScreen)
                continue;
            QRect screenRect = screen->geometry();

            // 检查屏幕是否在当前屏幕下方（使用物理坐标）
            if (screenRect.y() >= currentScreenBottomPhysical) {
                // 检查是否有水平重叠（支持垂直布局）
                // 使用物理坐标计算重叠
                int screenLeftPhysical = screenRect.x();
                int screenRightPhysical = screenRect.x() + static_cast<int>(screenRect.width() * scaleFactor);
                int currentLeftPhysical = currentRect.x();
                int currentRightPhysical = currentRect.x() + static_cast<int>(currentRect.width() * scaleFactor);
                bool hasHorizontalOverlap = (screenLeftPhysical < currentRightPhysical && screenRightPhysical > currentLeftPhysical);
                if (hasHorizontalOverlap) {
                    // 累加下方屏幕的高度（逻辑像素）
                    belowScreensHeight += screenRect.height();
                    qCDebug(layershell) << "Found below screen:" << screenRect.height() << "px";
                }
            }
        }

        // 如果没有找到下方屏幕，使用修正的回退算法（支持水平布局）
        if (belowScreensHeight == 0) {
            // 找到桌面最底边的物理边界
            int desktopBottomBoundaryPhysical = 0;
            for (auto screen : qApp->screens()) {
                int screenBottomPhysical = screen->geometry().y() + static_cast<int>(screen->geometry().height() * scaleFactor);
                if (desktopBottomBoundaryPhysical < screenBottomPhysical)
                    desktopBottomBoundaryPhysical = screenBottomPhysical;
            }

            // 计算物理距离，然后转换为逻辑像素用于后续计算
            int distancePhysical = desktopBottomBoundaryPhysical - currentScreenBottomPhysical;
            belowScreensHeight = static_cast<int>(distancePhysical / scaleFactor);
        }

        // 独占区域 = 下方区域物理高度 + 任务栏物理高度
        strut_partial.bottom = static_cast<uint32_t>(belowScreensHeight * scaleFactor + m_dlayerShellWindow->exclusionZone() * scaleFactor);

        qCDebug(layershell) << "AnchorBottom: belowScreensHeight=" << belowScreensHeight << "exclusionZone=" << m_dlayerShellWindow->exclusionZone()
                            << "result=" << strut_partial.bottom;

        strut_partial.bottom_start_x = static_cast<uint32_t>(m_window->geometry().x());
        strut_partial.bottom_end_x = static_cast<uint32_t>(m_window->geometry().x() + m_window->geometry().width() * scaleFactor);
    }

    qCDebug(layershell) << "update exclusion zone, winId:" << m_window->winId()
                        << ", (left, right, top, bottom)"
                        << strut_partial.left << strut_partial.right << strut_partial.top << strut_partial.bottom;
    xcb_ewmh_set_wm_strut_partial(&ewmh_connection, m_window->winId(), strut_partial);
}

void LayerShellEmulation::onScopeChanged()
{
    auto *x11Application = qGuiApp->nativeInterface<QNativeInterface::QX11Application>();
    if (!x11Application || !m_window->winId()) {
        return;
    }

    QString instanceName = m_dlayerShellWindow->scope();
    if (instanceName.isEmpty()) {
        // Don't set WM_CLASS for default scope, let X11 use its default behavior
        return;
    }

    // Set WM_CLASS property
    // Format: instance_name\0class_name\0
    // - instance_name: scope value (e.g., "dock", "notification")
    // - class_name: application binary name (e.g., "dde-shell")
    QString className = QCoreApplication::applicationName();
    QByteArray wmClassData;
    wmClassData.append(instanceName.toUtf8());
    wmClassData.append('\0');
    wmClassData.append(className.toUtf8());
    wmClassData.append('\0');

    xcb_icccm_set_wm_class(x11Application->connection(), m_window->winId(), wmClassData.length(), wmClassData.constData());

    qCDebug(layershell) << "Set WM_CLASS for window" << m_window->winId() << " wm_class:" << wmClassData;
}

void LayerShellEmulation::onInputRegionChanged()
{
    auto *x11Application = qGuiApp->nativeInterface<QNativeInterface::QX11Application>();
    if (!x11Application || !m_window->winId() || !m_dlayerShellWindow) {
        return;
    }

    if (m_dlayerShellWindow->inputRegion().isNull()) {
        // Reset input region (no shape constraint)
        xcb_shape_mask(x11Application->connection(), XCB_SHAPE_SO_SET, XCB_SHAPE_SK_INPUT, m_window->winId(), 0, 0, XCB_NONE);
        xcb_flush(x11Application->connection());
        return;
    }

    QRegion region = m_dlayerShellWindow->inputRegion();
    qreal scaleFactor = qGuiApp->devicePixelRatio();

    QVector<xcb_rectangle_t> rects;
    for (const QRect &r : region) {
        xcb_rectangle_t rect;
        rect.x = r.x() * scaleFactor;
        rect.y = r.y() * scaleFactor;
        rect.width = r.width() * scaleFactor;
        rect.height = r.height() * scaleFactor;
        rects.append(rect);
    }

    // Set the input shape via XCB
    // If rects vector is empty, the window will become completely transparent to input clicks (unclickable)
    xcb_shape_rectangles(x11Application->connection(), XCB_SHAPE_SO_SET, XCB_SHAPE_SK_INPUT,
                         XCB_CLIP_ORDERING_UNSORTED, m_window->winId(), 0, 0,
                         rects.size(), rects.data());
    xcb_flush(x11Application->connection());
}

// void X11Emulation::onKeyboardInteractivityChanged()
// {
//     // kwin no implentation on wayland
// }
DS_END_NAMESPACE
