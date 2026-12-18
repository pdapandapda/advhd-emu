#include "switch_config.h"
#include "config.h"

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace advhd {
namespace {

std::string trim(const std::string &in)
{
    size_t b = in.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return std::string();
    size_t e = in.find_last_not_of(" \t\r\n");
    return in.substr(b, e - b + 1);
}

std::string parentDirOf(const std::string &path)
{
    size_t slash = path.find_last_of('/');
    if (slash == std::string::npos) return std::string();
    if (slash == 0) return "/";
    return path.substr(0, slash);
}

} // namespace

std::string LauncherConfigPath()
{
#ifdef __SWITCH__
    return "sdmc:/advhd-emu.ini";
#else
    const char *env = getenv("ADVHD_LAUNCHER_CONFIG");
    if (env && *env) return env;
    const char *xdg = getenv("XDG_CONFIG_HOME");
    if (xdg && *xdg) return std::string(xdg) + "/advhd-emu/launcher.ini";
    const char *home = getenv("HOME");
    return std::string(home && *home ? home : ".") + "/.config/advhd-emu/launcher.ini";
#endif
}

LauncherConfig LoadLauncherConfig()
{
    LauncherConfig cfg;
    std::FILE *fp = std::fopen(LauncherConfigPath().c_str(), "r");
    if (!fp) return cfg;

    char buf[1024];
    while (std::fgets(buf, sizeof(buf), fp)) {
        std::string line = trim(buf);
        if (line.empty() || line[0] == '#' || line[0] == ';' || line[0] == '[') continue;
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = trim(line.substr(0, eq));
        std::string val = trim(line.substr(eq + 1));
        if (val.size() >= 2 && val.front() == '"' && val.back() == '"')
            val = val.substr(1, val.size() - 2);
        if (key == "renderer") cfg.renderer = val;
        else if (key == "last_target") cfg.last_target = val;
    }
    std::fclose(fp);
    return cfg;
}

void SaveLauncherConfig(const LauncherConfig &cfg)
{
    const std::string path = LauncherConfigPath();
#ifndef __SWITCH__
    std::string dir = parentDirOf(path);
    if (!dir.empty()) ensureDir(dir);
#endif
    std::FILE *fp = std::fopen(path.c_str(), "w");
    if (!fp) return;
    std::fprintf(fp, "# advhd-emu - built-in launcher settings\n");
    std::fprintf(fp, "# renderer: auto / opengles3 / opengles2 / opengles / opengl / software\n");
    std::fprintf(fp, "renderer=%s\n", cfg.renderer.empty() ? "auto" : cfg.renderer.c_str());
    std::fprintf(fp, "last_target=%s\n", cfg.last_target.c_str());
    std::fclose(fp);
}

void BootLog(const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    std::fprintf(stderr, "[boot] %s\n", buf);
    std::fflush(stderr);
}

} // namespace advhd
