#include <clocale>

#include "base/at_exit.h"
#include "base/command_line.h"
#include "base/logging.h"
#include "crOffice/qwen_service.h"

int main(int argc, char** argv) {
  base::CommandLine::Init(argc, argv);
  std::setlocale(LC_ALL, "");
  std::setlocale(LC_NUMERIC, "C");
  base::AtExitManager at_exit;
  LOG(INFO) << "Qwen CPU backend: x86-64-v3";
  return croffice::RunQwenService();
}
