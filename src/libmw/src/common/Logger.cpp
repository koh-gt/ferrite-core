#include <mw/common/Logger.h>

void null_logger(const char*, size_t, const std::string&) {}

static LoggerAPI::LogCallback LOGGER_CALLBACK = null_logger;
static LoggerAPI::LogLevel MIN_LOG_LEVEL = LoggerAPI::DBG;

namespace LoggerAPI
{
    void Initialize(const LogCallback& log_callback)
    {
        if (log_callback) {
            LOGGER_CALLBACK = log_callback;
        } else {
            LOGGER_CALLBACK = null_logger;
        }
    }

    void Log(
        const LoggerAPI::LogLevel log_level,
        const char* function,
        const size_t line,
        const std::string& message) noexcept
    {
        if (log_level >= MIN_LOG_LEVEL) {
            std::string formatted = StringUtil::Format("{}({}) - {}", function, line, message);

            if (formatted.back() != '\n') {
                formatted += "\n";
            }

            LOGGER_CALLBACK(function, line, formatted);
        }
    }
}
