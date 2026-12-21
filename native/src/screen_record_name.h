#pragma once

// 录屏文件名的纯逻辑（无 Win32 依赖，可在 Linux 上单测）。
//
// 背景（AUDIT2 录屏同秒覆盖）：旧 stem 只有秒级精度
// （DeskTidy_YYYYMMDD_HHMMSS），同秒内停录再开录会生成同名 stem，
// 新分段被 ffmpeg -y 直接覆盖旧分段，合并前又 DeleteFile(final)
// 删掉旧成片 —— 旧录像无声丢失。
//
// 修法两层：
//  1. stem 带毫秒（DeskTidy_YYYYMMDD_HHMMSS_mmm），同秒重录天然不同名；
//  2. 选名时再做存在性唯一化：候选 stem 的任一产物（成片/分段/合并
//     清单）已存在就追加 _2、_3……，绝不复用已有录像的名字。合并
//     选 final 名同样走 UniqueRecordStem，替代旧的「先删 final 再写」。
//
// 存在性判断由调用方以谓词注入（生产代码查文件系统，测试用集合），
// 本头文件只负责拼名与递增序号。

#include <cstdio>
#include <string>

// DeskTidy_YYYYMMDD_HHMMSS_mmm。毫秒恒 3 位补零，保证字典序=时间序。
inline std::wstring RecordStemFromParts(int year, int month, int day,
                                        int hour, int minute, int second,
                                        int millisecond) {
  wchar_t buf[64];
  std::swprintf(buf, sizeof(buf) / sizeof(buf[0]),
                L"DeskTidy_%04d%02d%02d_%02d%02d%02d_%03d", year, month, day,
                hour, minute, second, millisecond);
  return buf;
}

// 返回第一个未被占用的 stem：base 本身空闲就用 base，否则依次试
// base_2、base_3……直到 base_9999。exists(candidate) 为 true 表示该
// stem 已有产物、不可复用。全部占用时返回空串，调用方必须放弃本次
// 写入（宁可报错/保留分段，也不能覆盖已有录像）。
template <typename Exists>
std::wstring UniqueRecordStem(const std::wstring& base, Exists exists) {
  if (base.empty()) {
    return {};
  }
  if (!exists(base)) {
    return base;
  }
  for (int n = 2; n <= 9999; ++n) {
    std::wstring candidate = base + L"_" + std::to_wstring(n);
    if (!exists(candidate)) {
      return candidate;
    }
  }
  return {};
}
