#include "backend/ctr_controls.hpp"
#include "backend/ctr_profile.hpp"
#include "backend/ctr_save.hpp"
#include "backend/ctr_vfs.hpp"

#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string_view>

namespace fs = std::filesystem;

enum class Fault { none, close, backup, promote, promote_and_rollback };
static Fault fault = Fault::none;

extern "C" int __real_rename(const char*, const char*);
extern "C" int __wrap_rename(const char* from, const char* to) {
    const std::string_view src(from);
    if ((fault == Fault::backup && std::string_view(to).ends_with(".bak")) ||
        (fault == Fault::promote && src.ends_with(".tmp")) ||
        (fault == Fault::promote_and_rollback && (src.ends_with(".tmp") || src.ends_with(".bak")))) {
        errno = EIO;
        return -1;
    }
    return __real_rename(from, to);
}

extern "C" int __real_fclose(std::FILE*);
extern "C" int __wrap_fclose(std::FILE* stream) {
    const int result = __real_fclose(stream);
    if (fault != Fault::close) return result;
    errno = EIO;
    return EOF;
}

int main() {
    using namespace rd::ctr;
    char temp[] = "/tmp/rd-storage-XXXXXX";
    assert(mkdtemp(temp));
    const std::string root = std::string(temp) + "/profile";
    const std::string btz = root + "/IGN_WIN.BTZ";
    auto ctx = std::make_unique<rd::EngineContext>();
    rd::Engine engine(*ctx);
    CtrProfile profile(root);
    assert(profile.store(engine));
    assert(profile.verify_saved_settings());

    // A failed second write must leave the exact previous settings loadable.
    const auto first = ctx->menu.export_settings();
    ctx->menu.values[24][0] = 1;
    assert(first != ctx->menu.export_settings());
    for (auto failure : {Fault::close, Fault::backup, Fault::promote}) {
        fault = failure;
        assert(!profile.store(engine) && !profile.last_error().empty());
        fault = Fault::none;
        assert(profile.save_count() == 1 && profile.verify_saved_settings());
        assert(!fs::exists(btz + ".tmp"));
    }
    fault = Fault::promote_and_rollback;
    assert(!profile.store(engine));
    assert(!fs::exists(btz) && fs::exists(btz + ".bak"));
    CtrProfile reopened(root);
    assert(reopened.load(engine)); // Still read the backup on a read-only card.
    assert(ctx->menu.export_settings() == first);
    fault = Fault::none;
    assert(reopened.load(engine) && fs::exists(btz));
    assert(!fs::exists(btz + ".bak"));

    // A different valid profile must fail the byte-for-byte autotest check.
    ctx->menu.values[24][0] = 1;
    assert(reopened.store(engine) && reopened.verify_saved_settings());
    assert(!profile.verify_saved_settings());

    const std::string controls = root + "/controls.cfg";
    CtrControlMap map;
    map.set_button(CtrAction::accelerate, CtrButton::x);
    assert(save_control_map(controls, map));
    fs::rename(controls, controls + ".bak");
    std::ofstream(controls + ".tmp") << "accelerate=A";
    CtrControlMap loaded;
    assert(load_control_map(controls, loaded) && loaded == map);
    assert(fs::exists(controls));

    CtrVfs cache(root, root);
    const std::vector<rd::u8> bytes{1, 2, 3};
    assert(cache.write_user_file("CACHE\\LIGHT.TAB", bytes));
    fault = Fault::promote;
    assert(!cache.write_user_file("CACHE/LIGHT.TAB", {}));
    fault = Fault::none;
    std::vector<rd::u8> restored;
    assert(cache.read_file("cache/light.tab", restored) && restored == bytes);
    const std::string table = root + "/CACHE/LIGHT.TAB";
    fs::rename(table, table + ".bak");
    CtrVfs reopened_cache(root, root);
    assert(reopened_cache.read_file("cache/light.tab", restored) && restored == bytes);
    assert(fs::exists(table));

    const std::string ghost = root + "/GHOSTS/TEST.GST";
    assert(write_save(ghost, bytes));
    fs::rename(ghost, ghost + ".bak");
    assert(erase_save(ghost) && recover_save(ghost).empty());
    fs::remove_all(temp);
}
