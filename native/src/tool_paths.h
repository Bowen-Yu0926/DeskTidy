#pragma once

#include <string>
#include <vector>

// Locate helper binaries next to exe, under assets\, or on PATH.
std::wstring FindFfmpegExe();
// 按优先级返回所有已存在的 ffmpeg.exe 候选（去重），供录屏逐一能力探测，
// 避免单个残缺高优路径遮蔽已按需下载好的完整版本。
std::vector<std::wstring> FindAllFfmpegExes();
std::wstring FindFdExe();
std::wstring ExeDir();
