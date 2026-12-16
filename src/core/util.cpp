#include "util.h"

int g_logLevel = 1;

void logf(const char *cat, const char *fmt, ...)
{
    if (g_logLevel <= 0) return;
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    fprintf(stderr, "[%s] %s\n", cat, buf);
}
