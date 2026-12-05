#ifndef NTF_FONT_REGISTRATION_H
#define NTF_FONT_REGISTRATION_H

#include <QPair>
#include <QSet>
#include <QString>
#include <new>
#include <pthread.h>

// FIX 17 — repeated font registration. FontManager::loadFont registers a family with Qt on every
// call, and each registration invalidates Qt's font database. Remember each family and style whose
// call registered at least one font. A later call for the same pair is skipped until Nickel removes
// a family, which clears the record because the removal can take any registration with it.
struct ntf_font_registry {
    pthread_mutex_t lock;
    unsigned removals;                          // bumped by each removal
    QSet<QPair<QString, QString> > loaded;
};

// Fonts registered by the loadFont call running on this thread; -1 outside one. Per thread, so a
// registration made elsewhere during a slow call is not credited to it.
static __thread int ntf_font_registry_registered = -1;

// Report the result of one addApplicationFont call.
static inline void ntf_font_registry_note(int id) {
    if (id >= 0 && ntf_font_registry_registered >= 0) ntf_font_registry_registered++;
}

// Forget every recorded family. Called before and after Nickel removes a family, so a load that
// overlaps the removal on another thread is neither skipped nor recorded.
static inline void ntf_font_registry_forget(ntf_font_registry &registry) {
    pthread_mutex_lock(&registry.lock);
    registry.removals++;
    registry.loaded.clear();
    pthread_mutex_unlock(&registry.lock);
}

// Returns true when the call was skipped. Otherwise load() runs the original. The lock is not held
// across load(): Nickel can block there on D-Bus, and a removal on this thread must not deadlock.
// A removal during load() discards the result, and a load that registered nothing is not recorded,
// so the next call tries again as stock does.
template<typename Load>
static inline bool ntf_font_registry_load(ntf_font_registry &registry, const QString &family,
                                          const QString &style, Load load) {
    const QPair<QString, QString> key(family, style);
    pthread_mutex_lock(&registry.lock);
    const bool known = registry.loaded.contains(key);
    const unsigned removals = registry.removals;
    pthread_mutex_unlock(&registry.lock);
    if (known) return true;

    const int outer = ntf_font_registry_registered;
    ntf_font_registry_registered = 0;
    load();
    const int registered = ntf_font_registry_registered;
    ntf_font_registry_registered = outer;
    if (registered <= 0) return false;

    pthread_mutex_lock(&registry.lock);
    if (registry.removals == removals) {
        try {
            registry.loaded.insert(key);
        } catch (const std::bad_alloc &) {
            // Not recorded: the next call registers again, as stock does.
        }
    }
    pthread_mutex_unlock(&registry.lock);
    return false;
}

#endif
