/* hyenadtk-quick — the Qt Quick half of hyenadtk: DTK applications written in
 * QML (Image Viewer, Music, Album…) draw their title bar as Quick items, not
 * widgets.  Loaded by libhyenadtk.so only into processes that already use Qt
 * Quick.  It puts HyenaOS's traffic lights at the window's top-left corner
 * (a QQuickPaintedItem above everything), and hides DTK's window buttons and
 * the app icon in the corner. */
#include <QCoreApplication>
#include <QFile>
#include <QGuiApplication>
#include <QPainter>
#include <QPointer>
#include <QQuickItem>
#include <QQuickPaintedItem>
#include <QQuickWindow>
#include <QTextStream>
#include <QTimer>
#include <dlfcn.h>

class LightsItem : public QQuickPaintedItem {
public:
    explicit LightsItem(QQuickWindow *w) : QQuickPaintedItem(w->contentItem()), m_win(w) {
        setObjectName("HyenaTrafficLights");
        setAcceptHoverEvents(true);
        setAcceptedMouseButtons(Qt::LeftButton);
        setWidth(3 * 21 + 8); setHeight(26);
        setZ(1e9);
        connect(w, &QWindow::activeChanged, this, [this] { update(); });
    }
    void paint(QPainter *p) override {
        p->setRenderHint(QPainter::Antialiasing);
        const bool active = m_win->isActive();
        static const QColor fill[3] = { QColor(0xff, 0x5f, 0x57), QColor(0xfe, 0xbc, 0x2e), QColor(0x28, 0xc8, 0x40) };
        static const QColor glyph[3] = { QColor(0x4d, 0x10, 0x0a), QColor(0x7a, 0x45, 0x00), QColor(0x0a, 0x4b, 0x12) };
        for (int i = 0; i < 3; i++) {
            QPointF c(4 + 6.5 + i * 21, height() / 2.0);
            p->setPen(QPen(QColor(0, 0, 0, 36), 0.8));
            p->setBrush(active || m_hover ? fill[i] : QColor(128, 128, 128, 110));
            p->drawEllipse(c, 6.5, 6.5);
            if (!m_hover) continue;
            p->setPen(QPen(glyph[i], 1.4, Qt::SolidLine, Qt::RoundCap));
            if (i == 0) { p->drawLine(c + QPointF(-3, -3), c + QPointF(3, 3)); p->drawLine(c + QPointF(-3, 3), c + QPointF(3, -3)); }
            if (i == 1) p->drawLine(c + QPointF(-3.5, 0), c + QPointF(3.5, 0));
            if (i == 2) { p->drawLine(c + QPointF(-3.5, 0), c + QPointF(3.5, 0)); p->drawLine(c + QPointF(0, -3.5), c + QPointF(0, 3.5)); }
        }
    }
protected:
    void hoverEnterEvent(QHoverEvent *) override { m_hover = true; update(); }
    void hoverLeaveEvent(QHoverEvent *) override { m_hover = false; update(); }
    void mousePressEvent(QMouseEvent *e) override { e->accept(); }
    void mouseReleaseEvent(QMouseEvent *e) override {
        int i = int(e->position().x() / 21);
        if (i < 0 || i > 2 || e->position().y() < 0 || e->position().y() > height()) return;
        if (i == 0) m_win->close();
        else if (i == 1) m_win->showMinimized();
        else if (m_win->visibility() == QWindow::Maximized || m_win->visibility() == QWindow::FullScreen) m_win->showNormal();
        else m_win->showMaximized();
    }
private:
    QQuickWindow *m_win; bool m_hover = false;
};

class QuickHelper : public QObject {
public:
    explicit QuickHelper(QObject *parent) : QObject(parent) {
        m_dtk = dlopen("libdtk6declarative.so.6", RTLD_NOW | RTLD_NOLOAD) != nullptr;   /* a DTK QML app */
        qApp->installEventFilter(this);
        for (int ms : { 0, 400, 1500, 4000 })
            QTimer::singleShot(ms, this, [this] {
                for (QWindow *w : QGuiApplication::topLevelWindows())
                    if (auto *qw = qobject_cast<QQuickWindow *>(w)) if (qw->isVisible()) adapt(qw);
            });
    }
    bool eventFilter(QObject *o, QEvent *e) override {
        /* DTK's QML windows draw their own title bar: frameless before they are mapped */
        if (e->type() == QEvent::Show)
            if (auto *qw = qobject_cast<QQuickWindow *>(o)) makeFrameless(qw);
        if (e->type() == QEvent::Expose || e->type() == QEvent::Show)
            if (auto *qw = qobject_cast<QQuickWindow *>(o))
                QTimer::singleShot(200, this, [this, p = QPointer<QQuickWindow>(qw)] { if (p) adapt(p); });
        return false;
    }
    bool m_dtk = false;
    /* (windows shown before this helper existed get it from adapt(): Qt then drops
     * the window's xdg-decoration and hyena-wl removes its title bar) */
    void makeFrameless(QQuickWindow *qw) {
        if (m_dtk && !qw->transientParent() && (qw->type() == Qt::Window || qw->type() == Qt::Dialog) &&
            !(qw->flags() & Qt::FramelessWindowHint))
            qw->setFlags(qw->flags() | Qt::FramelessWindowHint);
    }
    static void collect(QQuickItem *it, QList<QQuickItem *> &out) {
        out << it;
        for (QQuickItem *c : it->childItems()) collect(c, out);
    }
    static QRectF sceneRect(QQuickItem *it) { return it->mapRectToScene(QRectF(0, 0, it->width(), it->height())); }

    void adapt(QQuickWindow *w) {
        if (!w->contentItem() || w->transientParent() || (w->flags() & Qt::Popup) == Qt::Popup) return;
        makeFrameless(w);
        QList<QQuickItem *> all; collect(w->contentItem(), all);
        if (QFile::exists("/tmp/hyenadtk-debug")) {
            QFile f(QString("/tmp/hyenadtk-quick-%1.log").arg(QCoreApplication::applicationName()));
            if (f.open(QIODevice::WriteOnly)) {
                QTextStream out(&f);
                for (QQuickItem *it : all) {
                    const QRectF r = sceneRect(it);
                    out << it->metaObject()->className() << " '" << it->objectName() << "' " << r.x() << "," << r.y() << " "
                        << r.width() << "x" << r.height() << (it->isVisible() ? "" : " hidden") << "\n";
                }
            }
        }
        /* the title bar: the topmost wide item whose type names it (TitleBar, AlbumTitle…) */
        qreal H = 0;
        for (QQuickItem *it : all) {
            const QByteArray cls = it->metaObject()->className();
            const QRectF r = sceneRect(it);
            if (it->isVisible() && cls.contains("Title") && r.top() <= 1 && r.width() > w->width() / 2 && r.height() >= 24 && r.height() <= 80)
                H = qMax(H, r.height());
        }
        if (H <= 0) { if (!w->property("hyenaRetry").toBool()) { w->setProperty("hyenaRetry", true); QTimer::singleShot(800, this, [this, p = QPointer<QQuickWindow>(w)] { if (p) adapt(p); }); } return; }
        auto *lights = static_cast<LightsItem *>(w->contentItem()->findChild<QQuickItem *>("HyenaTrafficLights"));
        const QRectF zone(0, 0, 84, H);
        for (QQuickItem *it : all) {
            if (it == lights) continue;
            const QByteArray cls = it->metaObject()->className();
            const QRectF r = sceneRect(it);
            const QString on = it->objectName();                /* the window buttons; the app menu (☰) stays */
            if (on == "minimizeBtn" || on == "maxOrWindedBtn" || on == "closeBtn" || on == "quitFullBtn" ||
                cls.contains("WindowMinButton") || cls.contains("WindowMaxButton") || cls.contains("WindowCloseButton")) { it->setVisible(false); continue; }
            /* the app icon as a button in the corner (Album): it sits in a row layout, so it is
             * kept as an invisible spacer as wide as the lights, and what follows moves right */
            if (it->isVisible() && it->isEnabled() && r.left() < 12 && r.width() >= 30 && r.width() <= 60 && r.height() >= 28 &&
                r.bottom() <= H + 1 && cls.contains("Button")) {
                bool icon = false;
                for (QQuickItem *c : it->childItems()) if (QByteArray(c->metaObject()->className()).contains("Icon")) icon = true;
                if (icon) {
                    const qreal wide = 9 + 71 + 10 - r.left();
                    it->setOpacity(0); it->setEnabled(false);
                    it->setImplicitWidth(wide); it->setWidth(wide);
                    continue;
                }
            }
            if (it->isVisible() && zone.contains(r) && r.width() <= 48 && r.width() >= 12 &&
                (cls.contains("Icon") || cls.contains("Image") || cls.contains("Logo")) && r.left() < 50)
                it->setVisible(false);                         /* the app icon in the corner */
        }
        if (!lights) lights = new LightsItem(w);
        lights->setX(9); lights->setY(qMax(0.0, (H - 26) / 2));
    }
};

extern "C" void hyena_quick_init() { new QuickHelper(qApp); }
