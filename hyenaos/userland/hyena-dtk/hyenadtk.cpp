/* hyenadtk — makes deepin's DTK applications part of the HyenaOS desktop.
 *
 * A Qt "generic" plugin (QT_QPA_GENERIC_PLUGINS=hyenadtk, set for the session)
 * loaded by every Qt 6 application of the deepin runtime:
 *
 *   • appearance: DTK takes light/dark from deepin's desktop services, which
 *     HyenaOS does not run; this plugin applies ~/.config/hyenaos/settings
 *     instead (appearance and accent colour) and follows its changes;
 *   • title bars: DTK draws its own (tabs, search, app menu) with the window
 *     buttons on the right; the buttons are replaced by HyenaOS's traffic
 *     lights at the top-left corner of the window, as in every other app.
 *
 * Build (glibc toolchain of the deepin runtime): see build.sh. */
#include <QApplication>
#include <QAbstractButton>
#include <QDir>
#include <QFile>
#include <QFileSystemWatcher>
#include <QGenericPlugin>
#include <dlfcn.h>
#include <QLayout>
#include <QMouseEvent>
#include <QPainter>
#include <QPointer>
#include <QTextStream>
#include <QTimer>
#include <QWidget>
#include <QWindow>

#include <DGuiApplicationHelper>
#include <DPalette>

DGUI_USE_NAMESPACE

static QString settingsPath() { return QDir::homePath() + "/.config/hyenaos/settings"; }

/* ── the traffic lights ──────────────────────────────────────────────────── */
class TrafficLights : public QWidget {
public:
    explicit TrafficLights(QWidget *window) : QWidget(window), m_win(window) {
        setAttribute(Qt::WA_TranslucentBackground);
        setMouseTracking(true);
        setFixedSize(3 * 21 + 8, 26);
        setObjectName("HyenaTrafficLights");
        setCursor(Qt::ArrowCursor);
    }
    void place(int titleHeight) {
        move(13 - 4, qMax(0, (titleHeight - height()) / 2));
        raise();
    }
protected:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const bool active = m_win->isActiveWindow();
        static const QColor fill[3] = { QColor(0xff, 0x5f, 0x57), QColor(0xfe, 0xbc, 0x2e), QColor(0x28, 0xc8, 0x40) };
        static const QColor glyph[3] = { QColor(0x4d, 0x10, 0x0a), QColor(0x7a, 0x45, 0x00), QColor(0x0a, 0x4b, 0x12) };
        for (int i = 0; i < 3; i++) {
            QPointF c(4 + 6.5 + i * 21, height() / 2.0);
            QColor f = active || m_hover ? fill[i] : QColor(128, 128, 128, 110);
            p.setPen(QPen(QColor(0, 0, 0, 36), 0.8));
            p.setBrush(f);
            p.drawEllipse(c, 6.5, 6.5);
            if (!m_hover) continue;
            p.setPen(QPen(glyph[i], 1.4, Qt::SolidLine, Qt::RoundCap));
            if (i == 0) { p.drawLine(c + QPointF(-3, -3), c + QPointF(3, 3)); p.drawLine(c + QPointF(-3, 3), c + QPointF(3, -3)); }
            if (i == 1) p.drawLine(c + QPointF(-3.5, 0), c + QPointF(3.5, 0));
            if (i == 2) { p.drawLine(c + QPointF(-3.5, 0), c + QPointF(3.5, 0)); p.drawLine(c + QPointF(0, -3.5), c + QPointF(0, 3.5)); }
        }
    }
    void enterEvent(QEnterEvent *) override { m_hover = true; update(); }
    void leaveEvent(QEvent *) override { m_hover = false; update(); }
    void mousePressEvent(QMouseEvent *e) override { e->accept(); }
    void mouseReleaseEvent(QMouseEvent *e) override {
        int i = int((e->position().x() - 4 + 4) / 21);
        if (i < 0 || i > 2 || !rect().contains(e->position().toPoint())) return;
        if (i == 0) m_win->close();
        else if (i == 1) m_win->showMinimized();
        else if (m_win->isMaximized() || m_win->isFullScreen()) m_win->showNormal();
        else m_win->showMaximized();
    }
private:
    QWidget *m_win; bool m_hover = false;
};

/* ── the helper living in every DTK application ─────────────────────────── */
class Helper : public QObject {
public:
    explicit Helper(QObject *parent) : QObject(parent) {
        qApp->installEventFilter(this);   /* widgets: Show of title bars; harmless without them */
        QDir().mkpath(QDir::homePath() + "/.config/hyenaos");
        m_watch.addPath(QDir::homePath() + "/.config/hyenaos");   // inotify: follows System Settings
        if (QFile::exists(settingsPath())) m_watch.addPath(settingsPath());
        connect(&m_watch, &QFileSystemWatcher::directoryChanged, this, [this] { schedule(); });
        connect(&m_watch, &QFileSystemWatcher::fileChanged, this, [this] { schedule(); });
        QTimer::singleShot(0, this, [this] { applySettings(); });
        if (!qobject_cast<QApplication *>(QCoreApplication::instance())) return;   /* QML-only app: no widgets */
        /* windows shown before the event loop started (most apps show theirs in main()) */
        for (int ms : { 0, 300, 1500 })
            QTimer::singleShot(ms, this, [this] {
                for (QWidget *w : QApplication::allWidgets())
                    if (isTitlebar(w) && w->isVisible()) adapt(w);
            });
    }

    void schedule() {
        if (QFile::exists(settingsPath()) && !m_watch.files().contains(settingsPath())) m_watch.addPath(settingsPath());
        QTimer::singleShot(150, this, [this] { applySettings(); });
    }

    void applySettings() {
        QString appearance = "dark", accent = "blue";
        QFile f(settingsPath());
        if (f.open(QIODevice::ReadOnly)) {
            QTextStream in(&f);
            while (!in.atEnd()) {
                const QString l = in.readLine();
                if (l.startsWith("appearance=")) appearance = l.mid(11).trimmed();
                else if (l.startsWith("accent=")) accent = l.mid(7).trimmed();
            }
        }
        static const QMap<QString, QColor> accents = {
            { "blue", QColor("#0A84FF") }, { "purple", QColor("#BF5AF2") }, { "pink", QColor("#FF375F") },
            { "red", QColor("#FF453A") }, { "orange", QColor("#FF9F0A") }, { "yellow", QColor("#FFD60A") },
            { "green", QColor("#30D158") }, { "graphite", QColor("#8E8E93") } };
        const auto type = appearance == "light" ? DGuiApplicationHelper::LightType : DGuiApplicationHelper::DarkType;
        auto *h = DGuiApplicationHelper::instance();
        h->setPaletteType(type);
        DPalette pal = h->standardPalette(type);
        const QColor a = accents.value(accent, accents["blue"]);
        pal.setColor(QPalette::Highlight, a);
        pal.setColor(QPalette::Link, a);
        h->setApplicationPalette(pal);
    }

    bool eventFilter(QObject *o, QEvent *e) override {
        if (e->type() == QEvent::Show && o->isWidgetType()) {
            QWidget *w = static_cast<QWidget *>(o);
            if (w->isWindow()) makeFrameless(w);
            if (isTitlebar(w)) QTimer::singleShot(0, this, [this, p = QPointer<QWidget>(w)] { if (p) adapt(p); });
            /* DTK shows its window buttons again when the window's state or title bar
             * changes (File Manager replaces its title bar after start-up): every time */
            else if (isWindowButton(w)) QTimer::singleShot(0, w, [w] { w->hide(); w->setFixedWidth(0); });
        }
        if ((e->type() == QEvent::Resize || e->type() == QEvent::WindowActivate || e->type() == QEvent::WindowDeactivate ||
             e->type() == QEvent::WindowStateChange) && o->isWidgetType()) {
            QWidget *w = static_cast<QWidget *>(o);
            if (w->isWindow())
                if (auto *tw = w->findChild<QWidget *>("HyenaTrafficLights", Qt::FindDirectChildrenOnly)) {
                    auto *tl = static_cast<TrafficLights *>(tw);
                    tl->place(titleHeight(w)); tl->update();
                }
        }
        return false;
    }

    /* A window with DTK's title bar draws its own frame: it tells the window server
     * so (frameless: Qt then drops its xdg-decoration object, hyena-wl sees it)
     * before it is mapped, so it never shows a second title bar. */
    static void makeFrameless(QWidget *w) {
        const Qt::WindowType type = w->windowType();
        if (type != Qt::Window && type != Qt::Dialog) return;
        if (w->windowFlags() & Qt::FramelessWindowHint) return;
        bool dtk = false;
        for (QWidget *c : w->findChildren<QWidget *>()) if (isTitlebar(c)) { dtk = true; break; }
        if (!dtk) return;
        w->overrideWindowFlags(w->windowFlags() | Qt::FramelessWindowHint);
        if (QWindow *h = w->windowHandle()) h->setFlags(h->flags() | Qt::FramelessWindowHint);
    }

    /* DTK's title bar, by class name: the plugin does not link libdtk6widget, so that
     * hyena-wl can tell DTK applications (which draw their own title bar) by it */
    static bool isTitlebar(QObject *o) { return o->inherits("Dtk::Widget::DTitlebar"); }

    static bool isWindowButton(QWidget *w) {
        const QByteArray cls = w->metaObject()->className();
        return cls.endsWith("DWindowMinButton") || cls.endsWith("DWindowMaxButton") || cls.endsWith("DWindowCloseButton") ||
               cls.endsWith("DWindowQuitFullButton");
    }

    /* Height of the window's title area: the corner container DTK apps put
     * there (File Manager's sidebar header), else the tallest visible DTitlebar. */
    int titleHeight(QWidget *win) {
        int h = 0;
        for (QWidget *c : win->findChildren<QWidget *>(QString(), Qt::FindDirectChildrenOnly)) {
            if (!c->isVisible() || c->objectName() == "HyenaTrafficLights") continue;
            const QRect g = c->geometry();
            if (g.top() == 0 && g.left() < 100 && g.height() >= 30 && g.height() <= 64 && !c->children().isEmpty()) h = qMax(h, g.height());
        }
        if (h) return h;
        for (QWidget *tb : win->findChildren<QWidget *>())
            if (isTitlebar(tb) && tb->isVisible() && tb->height() > 0) h = qMax(h, tb->mapTo(win, QPoint(0, 0)).y() + tb->height());
        return h ? h : 40;
    }

    void dump(QWidget *w, QTextStream &out, int depth) {
        if (depth > 7) return;
        QRect g(w->mapTo(w->window(), QPoint(0, 0)), w->size());
        out << QString(depth * 2, ' ') << w->metaObject()->className() << " '" << w->objectName() << "' "
            << g.x() << "," << g.y() << " " << g.width() << "x" << g.height() << (w->isVisible() ? "" : " hidden") << "\n";
        for (QObject *c : w->children()) if (c->isWidgetType()) dump(static_cast<QWidget *>(c), out, depth + 1);
    }

    void adapt(QWidget *tb) {
        QWidget *win = tb->window();
        if (win) makeFrameless(win);          /* title bars created after the window was shown */
        if (!win || win->property("hyenaAdapted").toBool()) return;
        win->setProperty("hyenaAdapted", true);
        /* the window buttons go: ours are at the corner */
        for (QWidget *b : tb->findChildren<QWidget *>()) {
            if (isWindowButton(b)) { b->hide(); b->setFixedWidth(0); }
        }
        /* the corner: app icons go, other controls move right of the lights */
        const int H = titleHeight(win);
        const QRect lights(9, (H - 26) / 2, 76, 26);
        for (QWidget *c : win->findChildren<QWidget *>()) {
            if (!c->isVisible() || c->objectName() == "HyenaTrafficLights" || !c->children().isEmpty() && c->metaObject()->className() == QByteArray("QWidget")) continue;
            const QRect g(c->mapTo(win, QPoint(0, 0)), c->size());
            if (!g.intersects(lights) || g.width() > 64 || g.height() > 64) continue;
            const QByteArray cls = c->metaObject()->className();
            const QByteArray name = c->objectName().toLatin1().toLower();
            const bool appIcon = g.left() < 48 && g.width() <= 40 && c->objectName().isEmpty() &&
                                 (cls.endsWith("DIconButton") || cls.endsWith("QLabel") || cls.endsWith("DLabel"));
            if (appIcon || name.contains("logo") || name.contains("appicon")) c->hide();
        }
        QTimer::singleShot(0, this, [this, w = QPointer<QWidget>(win), lights] {
            if (!w) return;
            /* content of a title bar (tabs…) starting under the lights: the bar's own margin grows */
            for (QWidget *tb : w->findChildren<QWidget *>()) {
                if (!isTitlebar(tb) || !tb->isVisible() || !tb->layout() || tb->property("hyenaShifted").toBool()) continue;
                int minx = 1 << 30;
                for (QWidget *c : tb->findChildren<QWidget *>()) {
                    if (!c->isVisible() || c->width() <= 1) continue;
                    const QRect g(c->mapTo(w, QPoint(0, 0)), c->size());
                    if (g.intersects(lights) && g.width() < tb->width() - 4) minx = qMin(minx, g.left());
                }
                if (minx == (1 << 30)) continue;
                QMargins m = tb->layout()->contentsMargins();
                m.setLeft(m.left() + lights.right() + 6 - minx);
                tb->layout()->setContentsMargins(m);
                tb->setProperty("hyenaShifted", true);
            }
            for (QWidget *c : w->findChildren<QWidget *>()) {
                if (!c->isVisible() || c->objectName() == "HyenaTrafficLights" || c->width() > 64 || c->height() > 64) continue;
                bool inBar = false;
                for (QWidget *a = c->parentWidget(); a && a != w; a = a->parentWidget()) if (a->property("hyenaShifted").toBool()) inBar = true;
                if (inBar) continue;
                const QRect g(c->mapTo(w, QPoint(0, 0)), c->size());
                if (!g.intersects(lights) || !c->children().isEmpty() && !qobject_cast<QAbstractButton *>(c)) continue;
                const int delta = lights.right() + 6 - g.left();
                QWidget *par = c->parentWidget();
                if (par && par != w && par->layout()) {
                    QMargins m = par->layout()->contentsMargins();
                    m.setLeft(m.left() + delta); par->layout()->setContentsMargins(m);
                    if (par->minimumWidth() == par->maximumWidth()) par->setFixedWidth(par->width() + delta);
                    else par->setMinimumWidth(par->width() + delta);
                } else c->move(c->x() + delta, c->y());
            }
        });
        auto *tl = new TrafficLights(win);
        tl->place(H);
        tl->show();
        win->installEventFilter(this);
        if (qEnvironmentVariableIsSet("HYENADTK_DEBUG") || QFile::exists("/tmp/hyenadtk-debug")) {
            QFile f(QString("/tmp/hyenadtk-%1.log").arg(QCoreApplication::applicationName()));
            if (f.open(QIODevice::WriteOnly)) { QTextStream out(&f); dump(win, out, 0); }
        }
    }

private:
    QFileSystemWatcher m_watch;
};

class HyenaDtkPlugin : public QGenericPlugin {
    Q_OBJECT
    Q_PLUGIN_METADATA(IID "org.qt-project.Qt.QGenericPluginFactoryInterface" FILE "hyenadtk.json")
public:
    QObject *create(const QString &key, const QString &) override {
        if (key.toLower() != "hyenadtk") return nullptr;
        /* only applications built on DTK: the helper waits for the application object */
        QTimer::singleShot(0, qApp, [] {
            new Helper(qApp);
            /* QML applications: the Qt Quick half, only where Qt Quick is already loaded */
            if (dlopen("libQt6Quick.so.6", RTLD_NOW | RTLD_NOLOAD))
                if (void *q = dlopen("/usr/lib/aarch64-linux-gnu/hyenaos/libhyenadtk-quick.so", RTLD_NOW))
                    if (auto init = reinterpret_cast<void (*)()>(dlsym(q, "hyena_quick_init"))) init();
        });
        return new QObject;                 /* Qt keeps the plugin's object; the helper lives on qApp */
    }
};

#include "hyenadtk.moc"
