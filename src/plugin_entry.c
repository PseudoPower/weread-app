#include "weread_app/weread_provider.h"

#if defined(_WIN32)
#define WRA_EXPORT __declspec(dllexport)
#else
#define WRA_EXPORT __attribute__((visibility("default")))
#endif

WRA_EXPORT const ibr_provider_t *ibr_plugin_entry(void);

const ibr_provider_t *ibr_plugin_entry(void) {
    return weread_provider_get();
}
