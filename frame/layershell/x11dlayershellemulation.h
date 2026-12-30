// SPDX-FileCopyrightText: 2023 - 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "dsglobal.h"
#include "dlayershellwindow.h"

#include <QAbstractNativeEventFilter>
#include <QObject>
#include <QPointer>
#include <QTimer>
#include <QWindow>

#include <xcb/xcb.h>

DS_BEGIN_NAMESPACE
class LayerShellEmulation : public QObject, public QAbstractNativeEventFilter
{
    Q_OBJECT
public:
    explicit LayerShellEmulation(QWindow* window, QObject* parent = nullptr);

private slots:
    void onLayerChanged();
    void onExclusionZoneChanged();
    void onScopeChanged();
    void onInputRegionChanged();

private:
    bool eventFilter(QObject *watched, QEvent *event) override;
    bool nativeEventFilter(const QByteArray &eventType, void *message, qintptr *result) override;
    void watchWindowManager();
    void updateLayout();
    void updatePreferredSize();
    void applyLocalGeometry(bool mapped = false);

    QWindow* m_window;
    DLayerShellWindow* m_dlayerShellWindow;
    QTimer m_exclusionZoneChangedTimer;
    QPointer<QScreen> m_layoutScreen;
    xcb_window_t m_root = XCB_WINDOW_NONE;
    xcb_window_t m_layoutWindow = XCB_WINDOW_NONE;
    bool m_windowManagerSupportsLayout = false;
};
DS_END_NAMESPACE
