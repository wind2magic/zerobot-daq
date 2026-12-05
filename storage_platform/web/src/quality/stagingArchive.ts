/**
 * 生成可复现的 ZIP，保留 sp-admin export-training 认识的暂存目录路径。
 *
 * - 条目按路径排序，同一输入产出同样的字节；不写入当前时钟，也不含可执行内容。
 * - 路径必须是相对路径，且不含空段、`.`、`..`、反斜杠与 NUL，否则抛错。
 * - 只用 stored（不压缩）方法，文件名按 UTF-8 编码，通用标志位为 0x0800。
 *
 * @param mapFiles 归档路径到文本内容的映射，其键集合同时决定条目清单。
 * @returns `application/zip` 类型的 Blob。
 */
export function stagingArchive(mapFiles: Record<string, string>): Blob {
  const encoder = new TextEncoder();
  const arrParts: Uint8Array[] = []; const arrDirectory: Uint8Array[] = []; let nOffset = 0;
  function crc32(arrBytes: Uint8Array): number { let nCrc = 0xffffffff; for (const nByte of arrBytes) { nCrc ^= nByte; for (let n = 0; n < 8; ++n) nCrc = (nCrc >>> 1) ^ ((nCrc & 1) ? 0xedb88320 : 0); } return (nCrc ^ 0xffffffff) >>> 0; }
  for (const strPath of Object.keys(mapFiles).sort()) {
    if (strPath.startsWith("/") || strPath.split("/").some((strSegment) => !strSegment || strSegment === ".." || strSegment === ".") || strPath.includes("\\") || strPath.includes("\0")) throw new Error("交付文件路径不合法");
    const arrName = encoder.encode(strPath); const arrData = encoder.encode(mapFiles[strPath]); const nCrc = crc32(arrData);
    const arrHeader = new Uint8Array(30); const view = new DataView(arrHeader.buffer);
    view.setUint32(0, 0x04034b50, true); view.setUint16(4, 20, true); view.setUint16(6, 0x0800, true); view.setUint16(12, 33, true); view.setUint32(14, nCrc, true); view.setUint32(18, arrData.length, true); view.setUint32(22, arrData.length, true); view.setUint16(26, arrName.length, true);
    arrParts.push(arrHeader, arrName, arrData);
    const arrCentral = new Uint8Array(46); const central = new DataView(arrCentral.buffer);
    central.setUint32(0, 0x02014b50, true); central.setUint16(4, 20, true); central.setUint16(6, 20, true); central.setUint16(8, 0x0800, true); central.setUint16(14, 33, true); central.setUint32(16, nCrc, true); central.setUint32(20, arrData.length, true); central.setUint32(24, arrData.length, true); central.setUint16(28, arrName.length, true); central.setUint32(42, nOffset, true);
    arrDirectory.push(arrCentral, arrName); nOffset += arrHeader.length + arrName.length + arrData.length;
  }
  const nDirectorySize = arrDirectory.reduce((nSum, arrPart) => nSum + arrPart.length, 0);
  const arrEnd = new Uint8Array(22); const end = new DataView(arrEnd.buffer);
  end.setUint32(0, 0x06054b50, true); end.setUint16(8, Object.keys(mapFiles).length, true); end.setUint16(10, Object.keys(mapFiles).length, true); end.setUint32(12, nDirectorySize, true); end.setUint32(16, nOffset, true);
  return new Blob([...arrParts, ...arrDirectory, arrEnd] as BlobPart[], { type: "application/zip" });
}
