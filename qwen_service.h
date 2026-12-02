#ifndef CROFFICE_QWEN_SERVICE_H_
#define CROFFICE_QWEN_SERVICE_H_

namespace croffice {
inline constexpr char kAiServiceSwitch[] = "ai-service";
inline constexpr char kQwenModelSwitch[] = "qwen-model";
int RunQwenService();
void ShutdownQwenService();
}  // namespace croffice

#endif  // CROFFICE_QWEN_SERVICE_H_
