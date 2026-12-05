// 并行运行器契约夹具：故意失败（退出码 3 —— 用来证明运行器原样聚合非零码，
// 而不是只认 1）。
console.log("  ok  fixture 失败前的检查");
console.error("FAIL fixture 故意失败（退出码 3）");
process.exit(3);
