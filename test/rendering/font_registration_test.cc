// Fix 17 regression. A stub stands in for Nickel's FontManager::loadFont: it registers a family's
// files through the same counting step as the mod's addApplicationFont hook. Kobo's family removal
// is emulated with Qt's per-id removal. Registrations and font database resets are real Qt calls.
#include "../../src/font_registration.h"
#include <QtCore/QHash>
#include <QtCore/QStringList>
#include <QtGui/QFontDatabase>
#include <QtGui/QGuiApplication>
#include <functional>
#include <thread>

static void check(bool condition, const char *message)
{
    if (!condition) qFatal("FAIL: %s", message);
}

static QString fonts;
static QHash<QString, QStringList> files;      // family -> font files the stub registers
static QHash<QString, QList<int> > ids;        // family -> live registrations
static int nickelLoads;                         // calls that reached the stub
static std::function<void()> duringLoad;        // runs once inside the next stub call

// What the Fix 7 hook does for each registration: register, then report the result.
static int add_application_font(const QString &path)
{
    const int id = QFontDatabase::addApplicationFont(path);
    ntf_font_registry_note(id);
    return id;
}

static void nickel_load_font(const QString &family, const QString &)
{
    ++nickelLoads;
    if (duringLoad) {
        std::function<void()> once;
        once.swap(duringLoad);
        once();
    }
    for (const QString &file : files.value(family)) {
        const int id = add_application_font(fonts + '/' + file);
        if (id >= 0) ids[family].append(id);
    }
}

// Kobo's QFontDatabase::removeApplicationFont(QString) removes every registration of a family.
static void kobo_remove_family(ntf_font_registry &registry, const QString &family)
{
    ntf_font_registry_forget(registry);
    for (int id : ids.take(family)) QFontDatabase::removeApplicationFont(id);
    ntf_font_registry_forget(registry);
}

static bool load_font(ntf_font_registry &registry, const QString &family, const QString &style = QString())
{
    return ntf_font_registry_load(registry, family, style, [&] { nickel_load_font(family, style); });
}

static int registrations(const QString &family) { return ids.value(family).size(); }

int main(int argc, char **argv)
{
    check(argc == 2, "supply the fixture font directory");
    QGuiApplication app(argc, argv);
    check(qVersion() == QStringLiteral("5.2.1"), "use the pinned Qt 5.2.1 runtime");
    fonts = QString::fromLocal8Bit(argv[1]);
    files.insert("Vollkorn", QStringList() << "Vollkorn-Regular.ttf");
    files.insert("Noto Sans", QStringList() << "NotoSans-Regular.ttf" << "NotoSansArabic-Regular.ttf");
    files.insert("Missing", QStringList() << "Missing-Regular.ttf");
    int resets = 0;
    QObject::connect(&app, &QGuiApplication::fontDatabaseChanged, [&] { ++resets; });
    ntf_font_registry registry = { PTHREAD_MUTEX_INITIALIZER, 0, QSet<QPair<QString, QString> >() };

    // Stock: each popup registers the family again and resets Qt's font database.
    for (int popup = 0; popup < 10; ++popup) nickel_load_font("Vollkorn", "");
    const int stockRegistrations = registrations("Vollkorn"), stockResets = resets;
    check(stockRegistrations == 10 && stockResets >= 10, "stock loads did not register each time");
    kobo_remove_family(registry, "Vollkorn");

    // Fix: the first popup registers, the next nine are skipped.
    nickelLoads = resets = 0;
    check(!load_font(registry, "Vollkorn"), "first load was skipped");
    for (int popup = 1; popup < 10; ++popup)
        check(load_font(registry, "Vollkorn"), "repeat load was not skipped");
    check(nickelLoads == 1 && registrations("Vollkorn") == 1, "repeat loads reached Nickel");
    const int fixedResets = resets;
    check(fixedResets >= 1 && fixedResets * 10 <= stockResets, "repeat loads still reset the font database");
    check(QFontDatabase().families().contains("Vollkorn"), "skipped family is not available");

    // Family and style are separate keys; a two-file family counts as registered.
    check(!load_font(registry, "Vollkorn", "Bold") && nickelLoads == 2, "a new style was skipped");
    check(!load_font(registry, "Noto Sans") && load_font(registry, "Noto Sans"), "second family not recorded");
    check(registrations("Noto Sans") == 2, "two-file family registered the wrong number of fonts");

    // Any removal clears every record: Kobo's removal can take more than the named family.
    nickelLoads = 0;
    kobo_remove_family(registry, "Vollkorn");
    check(!QFontDatabase().families().contains("Vollkorn"), "family survived its removal");
    check(!load_font(registry, "Vollkorn") && !load_font(registry, "Noto Sans"), "load after removal was skipped");
    check(nickelLoads == 2 && QFontDatabase().families().contains("Vollkorn"), "removed family did not return");

    // A load that registers nothing is not recorded, so a later call retries as stock does.
    nickelLoads = 0;
    check(!load_font(registry, "Missing") && !load_font(registry, "Missing") && nickelLoads == 2,
          "a failed load was remembered");

    // A removal while Nickel loads, here on the same thread, must not deadlock or keep the result.
    kobo_remove_family(registry, "Vollkorn");
    nickelLoads = 0;
    duringLoad = [&] { kobo_remove_family(registry, "Noto Sans"); };
    check(!load_font(registry, "Vollkorn"), "load during removal was skipped");
    check(!load_font(registry, "Vollkorn") && nickelLoads == 2, "a load overlapping a removal was recorded");
    check(load_font(registry, "Vollkorn") && nickelLoads == 2, "the reload was not recorded");

    // Registrations made by another thread during a load are not credited to it.
    kobo_remove_family(registry, "Vollkorn");
    nickelLoads = 0;
    files.insert("Empty", QStringList());
    duringLoad = [] {
        std::thread other([] { ntf_font_registry_note(1); });
        other.join();
    };
    check(!load_font(registry, "Empty") && !load_font(registry, "Empty") && nickelLoads == 2,
          "another thread's registration was credited to this load");
    check(ntf_font_registry_registered == -1, "registration counter leaked out of a load");

    qDebug("PASS: font registration dedupe, 10 popups: stock %d registrations and %d database resets, fixed 1 and %d",
           stockRegistrations, stockResets, fixedResets);
    return 0;
}
