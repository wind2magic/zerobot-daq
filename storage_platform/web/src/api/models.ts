/**
 * API 契约类型的兼容入口。
 *
 * - 类型按领域拆分在 models 目录，此文件只重新导出，不定义类型。
 * - 新增领域需同时建文件并在此登记，否则调用方拿不到对应类型。
 */
export * from "./models/common";
export * from "./models/packages";
export * from "./models/conversions";
export * from "./models/annotations";
export * from "./models/uploads";
