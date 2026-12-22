// advhd kernel entry for the unified vnrun frontend.
//
// The standalone advhd-emu executable keeps its own main(); the shared-library
// target compiles the same sources with -Dmain=advhd_main and links this file,
// which exports vn_kernel_get_api().
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <string>
#include <vector>

#include "vn_kernel.h"

// Defined in main.cpp when compiled with -Dmain=advhd_main.
int advhd_main(int argc, char **argv);

static bool is_regular_file(const char *p)
{
    struct stat st;
    return p && stat(p, &st) == 0 && S_ISREG(st.st_mode);
}

static bool is_directory(const char *p)
{
    struct stat st;
    return p && stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}

static std::string parent_dir(const std::string &path)
{
    std::string p = path;
    while (p.size() > 1 && p.back() == '/') p.pop_back();
    size_t slash = p.find_last_of('/');
    if (slash == std::string::npos) return ".";
    if (slash == 0) return "/";
    return p.substr(0, slash);
}

static int advhd_kernel_run(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "advhd kernel: missing game path\n");
        return 2;
    }
    std::string path = argv[1];
    std::string game_dir;
    if (is_directory(path.c_str())) {
        game_dir = path;
    } else if (is_regular_file(path.c_str())) {
        game_dir = parent_dir(path);
    } else {
        fprintf(stderr, "advhd kernel: path not found: %s\n", path.c_str());
        return 2;
    }
    while (game_dir.size() > 1 && game_dir.back() == '/') game_dir.pop_back();

    // advhd main: advhd-emu <gameDir> [options...]
    std::vector<char *> args;
    args.push_back((char *)"advhd-emu");
    args.push_back((char *)game_dir.c_str());
    for (int i = 2; i < argc; i++) args.push_back(argv[i]);
    args.push_back(nullptr);

    return advhd_main((int)args.size() - 1, args.data());
}

static const vn_kernel_api g_api = {
    VN_KERNEL_ABI_VERSION,
    "advhd",
    "AdvHD (advhd-emu)",
    "AdvHD (WillPlus) .arc/.ws2 script engine",
    advhd_kernel_run,
};

VN_KERNEL_EXPORT const vn_kernel_api *vn_kernel_get_api(void)
{
    return &g_api;
}
