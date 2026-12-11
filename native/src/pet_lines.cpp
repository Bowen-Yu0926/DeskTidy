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

// 墨墨（黑猫）：傲娇短句，嘴硬心软，绝不承认自己喜欢被摸。
const wchar_t* BlackcatLine(const char* action) {
  if (std::strcmp(action, "pet") == 0) {
    return Pick({L"哼……就、就这一次。", L"别误会，我只是懒得躲。", L"呼噜……才没有！你听错了。"});
  }
  if (std::strcmp(action, "wake") == 0) {
    return Pick({L"吵醒本猫了，赔鱼干。", L"……早。别盯着看。"});
  }
  if (std::strcmp(action, "wait") == 0) {
    return Pick({L"本猫在巡视领地。", L"洗脸呢，别偷看。", L"哼，等等你也不是不行。"});
  }
  if (std::strcmp(action, "hold") == 0) {
    return Pick({L"放、本、猫、下、来。", L"拎后颈皮？记仇了。"});
  }
  if (std::strcmp(action, "fall") == 0) {
    return Pick({L"猫都是这样落地的，懂？", L"没摔。刚才那是表演。"});
  }
  if (std::strcmp(action, "trash") == 0) {
    return Pick({L"一爪子拍飞，干净了。", L"这种小事也要本猫出手？", L"哼，处理完毕。"});
  }
  return L"";
}

// 老哲（希腊哲学家）：掉书袋口吻，张口闭口都是道理，胡须与卷轴是命根子。
const wchar_t* PhilosopherLine(const char* action) {
  if (std::strcmp(action, "pet") == 0) {
    return Pick({L"哎哟，胡须乱了——罢了，快乐即是善。", L"月桂冠歪了？无妨，智慧不在冠上。", L"哈哈，此乃灵魂的按摩。"});
  }
  if (std::strcmp(action, "wake") == 0) {
    return Pick({L"梦里我已悟道，醒来又忘了。", L"新的一天，新的问题。"});
  }
  if (std::strcmp(action, "wait") == 0) {
    return Pick({L"卷轴里自有黄金屋……是真理。", L"读到妙处，当浮一大白。", L"嗯，此言甚合我意。"});
  }
  if (std::strcmp(action, "hold") == 0) {
    return Pick({L"放我下来，我还要思考人生！", L"卷轴抱紧了，知识不能掉。"});
  }
  if (std::strcmp(action, "fall") == 0) {
    return Pick({L"跌倒也是认识世界的一种方式。", L"卷轴接住了，体面也保住了。"});
  }
  if (std::strcmp(action, "trash") == 0) {
    return Pick({L"此稿不通，揉之弃之。", L"谬论当如纸团，抛之脑后。", L"删繁就简，大道至简。"});
  }
  return L"";
}

// 布里茨（绿色机甲）：机械腔，句句带“哔”，沉稳里透着憨。
const wchar_t* MechLine(const char* action) {
  if (std::strcmp(action, "pet") == 0) {
    return Pick({L"哔——装甲温度上升，好舒服。", L"哔哔！眼灯都弯了。", L"检测到快乐，哔，继续摸。"});
  }
  if (std::strcmp(action, "wake") == 0) {
    return Pick({L"哔——系统启动，眼灯亮起。", L"休眠结束，哔，布里茨报到。"});
  }
  if (std::strcmp(action, "wait") == 0) {
    return Pick({L"哔，扫描中……一切正常。", L"站岗模式，蒸汽阀泄压，哔——", L"哔哔，正在等你下令。"});
  }
  if (std::strcmp(action, "hold") == 0) {
    return Pick({L"哔？！脚、脚离地了！", L"警告：布里茨被拎起来了，哔哔哔！"});
  }
  if (std::strcmp(action, "fall") == 0) {
    return Pick({L"哔……眼灯转圈了，正在重启。", L"重砸完毕，装甲完好，哔。"});
  }
  if (std::strcmp(action, "trash") == 0) {
    return Pick({L"哔，纸团捏扁，抛投完毕。", L"垃圾清除，桌面恢复整洁，哔。", L"哔哔，机械手出击！"});
  }
  return L"";
}

// 剑仙：清冷、从容、仙气，非可爱挂。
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
  } else if (_wcsicmp(character.c_str(), L"blackcat") == 0) {
    line = BlackcatLine(action);
  } else if (_wcsicmp(character.c_str(), L"philosopher") == 0) {
    line = PhilosopherLine(action);
  } else if (_wcsicmp(character.c_str(), L"mech") == 0) {
    line = MechLine(action);
  } else {
    line = HoodieLine(action);
  }
  return line ? line : L"";
}
