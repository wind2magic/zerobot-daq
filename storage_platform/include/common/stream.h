#pragma once

/**
 * @file stream.h
 * @brief 大对象（Blob/媒体）的分块流式正文接口。
 *
 * 约束：
 *   - 接入层在响应头写完后按固定块大小循环 readRange；引擎实现从本地/远端块存储
 *     读取请求区间。内容寻址的块读取本身是流式的。
 *   - 峰值内存与接入层块大小同阶，与对象大小无关。
 */

#include <cstdint>
#include <string>

namespace sp {

class ChunkedBody {
public:
    virtual ~ChunkedBody() = default;
    ChunkedBody(const ChunkedBody &) = delete;
    ChunkedBody &operator=(const ChunkedBody &) = delete;

    /**
     * @brief 读取 [u64Offset, u64Offset + u64Length) 并写入 strOut。
     * @return false 表示读取失败；此时若响应已开始发送，接入层只能断连。
     * @note 偏移与长度均为字节；strOut 是追加还是清零由实现决定。
     */
    virtual bool readRange(uint64_t u64Offset, uint64_t u64Length, std::string &strOut) = 0;

protected:
    ChunkedBody() = default;
};

}  // namespace sp
