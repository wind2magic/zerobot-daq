// 并行运行器契约夹具：正常通过的测试文件。
// 位于 test_fixtures/ 而不是 web/ 顶层，因此不会被 npm test 自动发现；
// 只由 test_web_test_runner.mjs 以显式路径驱动。
console.log("  ok  fixture 通过");
process.exit(0);
