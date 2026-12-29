#include <clap/clap.h>
#include <cstdlib>
// Fault injection: an abrupt scanner-process exit, with no Windows crash dialog.
static bool CLAP_ABI init(const char *)
{
    std::_Exit(86);
}
static void CLAP_ABI deinit() {}
static const void *CLAP_ABI factory(const char *)
{
    return nullptr;
}
extern "C" __declspec(dllexport) const clap_plugin_entry_t clap_entry{CLAP_VERSION, init, deinit, factory};
