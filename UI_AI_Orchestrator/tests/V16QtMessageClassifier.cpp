#include "V16QtMessageClassifier.hpp"

#include <cstring>

namespace v16 {

QtMessageClass classifyQtMessage(QtMsgType type, const char* category, const QString& message) noexcept
{
    if (type != QtWarningMsg && type != QtCriticalMsg && type != QtFatalMsg) return QtMessageClass::OrdinaryLog;
    if (type == QtWarningMsg && category != nullptr && std::strcmp(category, "qt.qpa.mime") == 0
        && message == QLatin1String("Retrying to obtain clipboard.")) {   // the WHOLE text: any prefix, suffix, whitespace, case or NUL difference fails
        return QtMessageClass::ClipboardRetryDiagnostic;
    }
    return QtMessageClass::StopClass;
}

} // namespace v16
