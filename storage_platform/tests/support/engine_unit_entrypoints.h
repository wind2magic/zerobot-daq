// 引擎单测的进程级入口（P0-6）：ticker fail-stop 子进程模式与 python 集成用例的现场预置。
// 这些入口由 tests/support/engine_unit_entrypoints.cpp 定义，storage-unit 与每个引擎域
// 测试目标都链接同一份实现，避免每个目标重复编译 fixture。
#ifndef SP_TESTS_SUPPORT_ENGINE_UNIT_ENTRYPOINTS_H
#define SP_TESTS_SUPPORT_ENGINE_UNIT_ENTRYPOINTS_H

#include <filesystem>

// 子进程入口：构造引擎后真实触发 ticker fail-stop，进程应以 EXIT_FAILURE 终止。
int runEngineUnitTickerFailStopChild(const std::filesystem::path &pathRoot);
// 现场预置入口：命中对应环境变量时写入现场并返回 true（调用方应直接退出、不跑单测）。
bool seedLegacyProjectsForTest();
bool seedRepairSnapshotForTest();
bool seedLegacyManifestForTest();

#endif  // SP_TESTS_SUPPORT_ENGINE_UNIT_ENTRYPOINTS_H
