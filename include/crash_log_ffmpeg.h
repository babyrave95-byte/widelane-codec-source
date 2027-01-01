#pragma once
// FFmpegs egna felmeddelanden i loggen, till exempel när en film är skadad. De skrivs ut som förut också.
#include "crash_log.h"
#include <cstdarg>
extern "C" {
#include <libavutil/log.h>
}

namespace crashlog {
inline void listen_to_ffmpeg() {
    av_log_set_callback([](void* who, int level, const char* format, va_list args) {
        va_list again;
        va_copy(again, args);
        av_log_default_callback(who, level, format, args);
        if (level >= 0 && level <= AV_LOG_ERROR && level <= av_log_get_level()) {
            char text[1000];
            int first = 1;
            av_log_format_line2(who, level, format, again, text, sizeof text, &first);
            warn(text);
        }
        va_end(again);
    });
}
}
