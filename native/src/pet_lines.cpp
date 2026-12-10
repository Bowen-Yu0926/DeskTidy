#include "pet_lines.h"

#include <Windows.h>

#include <cstring>
#include <vector>

namespace {

const wchar_t* Pick(const std::vector<const wchar_t*>& lines) {
  if (lines.empty()) {
    return L"";
  }
  return lines[static_cast<size_t>(GetTickCount()) % lines.size()];
}

const wchar_t* HoodieLine(const char* action) {
  if (std::strcmp(action, "pet") == 0) {
    return Pick({L"嘿嘿，好啦好啦。", L"谢谢你～", L"再摸摸！"});
  }
  if (std::strcmp(action, "wake") == 0) {
    return Pick({L"醒啦！", L"伸个懒腰～"});
  }
  if (std::strcmp(action, "wait") == 0) {
    return Pick({L"趴着打会儿游戏～", L"等你哦～", L"这关马上过！"});
  }
  if (std::strcmp(action, "fall") == 0) {
    return Pick({L"哇——！", L"落地落地！"});
  }
  if (std::strcmp(action, "trash") == 0) {
    return Pick({L"折个纸飞机～", L"飞走啦！", L"帮你删掉咯。"});
  }
  return L"";
}

const wchar_t* VoyageLine(const char* action) {
  if (std::strcmp(action, "pet") == 0) {
    return Pick({L"耶！好开心！", L"谢谢你～", L"再摸摸！", L"跳起来！"});
  }
  if (std::strcmp(action, "wake") == 0) {
    return Pick({L"醒啦！", L"伸个懒腰～"});
  }
  if (std::strcmp(action, "wait") == 0) {
    return Pick({L"刷刷手机～", L"这条好有趣！", L"等你哦，我再看一眼。"});
  }
  if (std::strcmp(action, "fall") == 0) {
    return Pick({L"哇——飞起来啦！", L"噗通，落地！"});
  }
  if (std::strcmp(action, "trash") == 0) {
    return Pick({L"揉成一团～", L"进回收站啦。", L"帮你扔掉。"});
  }
  return L"";
}

const wchar_t* PixehoodLine(const char* action) {
  if (std::strcmp(action, "pet") == 0) {
    return Pick({L"哔哔——摸到像素啦。", L"谢谢你～", L"再摸摸！"});
  }
  if (std::strcmp(action, "wake") == 0) {
    return Pick({L"加载完成！", L"醒啦～"});
  }
  if (std::strcmp(action, "wait") == 0) {
    return Pick({L"打一局像素游戏～", L"等你哦～", L"这关马上过！"});
  }
  if (std::strcmp(action, "fall") == 0) {
    return Pick({L"掉帧了——！", L"软着陆！"});
  }
  if (std::strcmp(action, "trash") == 0) {
    return Pick({L"折个纸飞机～", L"飞走啦！", L"帮你删掉咯。"});
  }
  return L"";
}

// 蕉蕉：憨憨乐天派，满脑子香蕉，偶尔蹦一句 Banana!
const wchar_t* JiaojiaoLine(const char* action) {
  if (std::strcmp(action, "pet") == 0) {
    return Pick({L"嘿嘿，叶子都开心竖起来啦！", L"再摸摸嘛～", L"Banana! 啊不是，是谢谢你！"});
  }
  if (std::strcmp(action, "wake") == 0) {
    return Pick({L"蕉蕉醒啦！", L"叶子伸个懒腰～"});
  }
  if (std::strcmp(action, "wait") == 0) {
    return Pick({L"这根香蕉闻起来真甜～", L"抱着香蕉就是抱着全世界！", L"深吸一口，快乐！"});
  }
  if (std::strcmp(action, "hold") == 0) {
    return Pick({L"拎叶子要轻点哦～", L"哇，飞起来啦！"});
  }
  if (std::strcmp(action, "fall") == 0) {
    return Pick({L"哇——叶子要飞走啦！", L"一屁股坐好啦，没事没事！"});
  }
  if (std::strcmp(action, "trash") == 0) {
    return Pick({L"揉成一团，扔掉！", L"帮你丢掉啦！", L"纸团也要说拜拜～"});
  }
  return L"";
}

// 白衣剑仙：清冷、从容、仙气，非可爱挂。
const wchar_t* XianjianLine(const char* action) {
  if (std::strcmp(action, "pet") == 0) {
    return Pick({L"……多谢。", L"有礼了。", L"嗯，甚好。"});
  }
  if (std::strcmp(action, "sleep") == 0) {
    return Pick({L"且歇片刻。", L"倚剑小憩……", L"Zzz……"});
  }
  if (std::strcmp(action, "wake") == 0) {
    return Pick({L"神清气爽。", L"该启程了。"});
  }
  if (std::strcmp(action, "wait") == 0) {
    return Pick({L"静候片刻。", L"且听风吟。", L"在此稍候。"});
  }
  if (std::strcmp(action, "fall") == 0) {
    return Pick({L"失……失礼了。", L"无妨。"});
  }
  if (std::strcmp(action, "trash") == 0) {
    return Pick({L"尘归尘，土归土。", L"御剑去了。", L"就此别过。"});
  }
  return L"";
}

}  // namespace

std::wstring PetActionLine(const std::wstring& character, const char* action) {
  if (!action || !*action) {
    return {};
  }
  const wchar_t* line = nullptr;
  if (_wcsicmp(character.c_str(), L"voyage") == 0) {
    line = VoyageLine(action);
  } else if (_wcsicmp(character.c_str(), L"pixehood") == 0) {
    line = PixehoodLine(action);
  } else if (_wcsicmp(character.c_str(), L"xianjian") == 0) {
    line = XianjianLine(action);
  } else if (_wcsicmp(character.c_str(), L"jiaojiao") == 0) {
    line = JiaojiaoLine(action);
  } else {
    line = HoodieLine(action);
  }
  return line ? line : L"";
}
