/**
 * @file main.cpp
 * @author Arian Ajdari
 * @brief aember-updated: system updates on A/B slots. Without arguments the
 *        service (PID 1 starts it from services.json, "ipc": true); with a
 *        command its own client (`aember-updated status`, ...).
 * @version 0.1
 * @date 2026-12-08
 *
 * @copyright Copyright (c) 2026, Aember, All rights reserved.
 */
#include <aember-services/updated/updated.h>

int main(int argc, char** argv) {
  const aember::updated::UpdatedOptions options;
  if (argc > 1) return aember::updated::RunClient(options, argc, argv);
  return aember::updated::RunUpdated(options);
}
