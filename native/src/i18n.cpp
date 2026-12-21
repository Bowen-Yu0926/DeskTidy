#include "i18n.h"

#include "paths_util.h"

#include <Windows.h>

#include <cstring>
#include <fstream>
#include <string>
#include <unordered_map>

namespace {

std::string g_lang = "zh";

std::wstring LangFile() {
  return JoinPath(NativeDataDir(), L"ui_lang.txt");
}

void Persist() {
  std::ofstream out(LangFile(), std::ios::binary);
  if (!out) {
    return;
  }
  out << g_lang << "\n";
}

const std::unordered_map<std::string, std::wstring>& MapZh() {
  static const std::unordered_map<std::string, std::wstring> m = {
      {"settings", L"设置"},
      {"notes", L"记事本"},
      {"search", L"文件搜索"},
      {"screenshot", L"截图"},
      {"record", L"录屏 开/关"},
      {"updates", L"检查更新"},
      {"peek", L"Peek 显隐分区"},
      {"toggle_fences", L"显示/隐藏分区"},
      {"page1", L"工作"},
      {"page2", L"文档"},
      {"whitelist", L"整理白名单…"},
      {"autostart", L"开机启动"},
      {"restore_chrome", L"恢复桌面层"},
      {"hotkey_help", L"快捷键说明"},
      {"exit", L"退出"},
      {"language", L"语言 / Language"},
      {"calculator", L"计算器"},
      {"page_folders", L"分页文件夹…"},
      {"help", L"帮助"},
      {"bold", L"粗体"},
      {"italic", L"斜体"},
      {"underline", L"下划线"},
      {"add", L"添加"},
      {"delete", L"删除"},
      {"save", L"保存"},
      {"cancel", L"取消"},
      {"ok", L"确定"},
      {"title", L"标题"},
      {"username", L"用户"},
      {"password", L"密码"},
      {"url", L"网址"},
      {"export", L"导出"},
      {"import", L"导入"},
      {"file", L"文件"},
      {"view", L"视图"},
      {"edit", L"编辑"},
      {"format", L"格式"},
      {"fence_rename", L"重命名分区…"},
      {"fence_collapse", L"折叠分区"},
      {"fence_expand", L"展开分区"},
      {"fence_paste", L"粘贴文件"},
      {"fence_style", L"成套主题"},
      // 成套主题名（2026-12-11 六套 + 跟随壁纸；退役的雾白/静谧灰/奶油
      // 不再有条目，旧 id 由 NormalizeFenceStyleId 归一到新主题）。
      {"theme_cloud", L"云白"},
      {"theme_obsidian", L"曜石"},
      {"theme_celadon", L"青瓷"},
      {"theme_sunset", L"暮金"},
      {"theme_navy", L"深海"},
      {"theme_liquid_glass", L"琉璃"},
      {"theme_chameleon", L"跟随壁纸"},
      {"fence_opacity", L"透明度"},
      {"fence_view", L"视图"},
      {"view_grid", L"网格"},
      {"view_list", L"列表"},
      {"opacity_follow", L"跟随样式"},
      {"opacity_opaque", L"不透明"},
      {"record_title", L"录屏"},
      {"record_settings", L"录屏设置"},
      {"record_saved", L"录屏设置已保存。"},
      {"record_pause", L"暂停"},
      {"record_resume", L"继续"},
      {"record_stop", L"停止"},
      {"layout_editor", L"布局编辑"},
      {"layout_apply", L"应用"},
      {"layout_add", L"添加分区"},
      {"layout_delete", L"删除选中"},
      {"layout_keep_one", L"至少保留一个分区。"},
      {"layout_no_system", L"系统分区不能删除。"},
      {"layout_page_locked", L"该页面已锁定，请先解锁再删除。"},
      {"search_title", L"文件搜索"},
      {"search_hint", L"文件搜索  ·  输入即搜 · Esc 关闭"},
      {"search_open", L"打开"},
      {"search_all_drives", L"搜索所有固定磁盘"},
      {"tool_record", L"录屏"},
      {"tool_calculator", L"计算器"},
      {"notes_paste_html", L"粘贴 HTML 为 Markdown"},
      {"notes_template", L"插入模板"},
      {"hk_capture_title", L"按下新快捷键…"},
      {"hk_capture_hint", L"请按下组合键（Esc 取消）"},
      {"hk_help_title", L"快捷键说明"},
      {"hk_help_intro", L"DeskTidy 全局快捷键\n\n"},
      {"hk_help_footer",
       L"\n在「设置 → 快捷键」中点「修改」可重新绑定。\n"
       L"配置文件：%LocalAppData%\\DeskTidyNative\\hotkeys.json"},
      {"hk_unbound", L"（未绑定）"},
      {"hk_organize", L"一键整理"},
      {"hk_toggle_fences", L"显示/隐藏分区"},
      {"hk_toggle_icons", L"显示/隐藏桌面图标"},
      {"hk_peek_fences", L"临时查看分区"},
      {"hk_page_next", L"下一页"},
      {"hk_page_prev", L"上一页"},
      {"hk_screenshot", L"区域截图"},
      {"hk_show_screenshot", L"显示截图贴图"},
      {"hk_screen_record", L"录屏（开始/结束）"},
      {"hk_file_search", L"文件搜索"},
      {"hk_calculator", L"计算器"},
      {"hk_settings", L"打开设置"},
      {"hk_notes", L"打开记事本"},
      {"rename_fence", L"重命名分区"},
      {"rename_fence_label", L"新标题："},
      {"rename_page", L"重命名页面"},
      {"rename_page_label", L"页面名称："},
      {"rename_item", L"重命名"},
      {"rename_item_label", L"新名称："},
      {"snap_mgr_title", L"管理布局快照"},
      {"snap_delete", L"删除"},
      {"snap_restore_ask", L"恢复快照？恢复将覆盖当前布局；覆盖前会自动把当前布局备份为「恢复前」快照，可再恢复回来。"},
      {"snap_restore_title", L"恢复快照"},
      {"snap_read_fail", L"读取快照失败。"},
      {"snap_delete_ask", L"删除此快照？"},
      {"snap_delete_title", L"删除快照"},
      {"snap_delete_fail", L"删除失败。"},
      {"snap_empty", L"还没有快照。请先「保存布局快照」。"},
      {"snap_title", L"布局快照"},
      {"fence_refresh", L"刷新分区"},
      {"fence_dissolve", L"解散分区"},
      {"fence_hide", L"隐藏分区"},
      {"menu_unpin", L"移出分区"},
      {"wl_add_item", L"加入整理白名单"},
      {"wl_remove_item", L"移出整理白名单"},
      {"menu_move_page", L"移动到分页"},
      {"notes_open_in_notepad", L"用记事本打开"},
      // 宠物右键菜单（2026-12-11 精简）：角色名头部 + 待机 +
      // 角色专属等待（始终显示专属名，休息中选中实底；待机承担
      // 回待机/叫醒）。角色名与设置页 PET_META 一致；角色切换在
      // 设置页，菜单不再放角色圈与鼠标直达姿态。
      {"pet_char_hoodie", L"贝贝"},
      {"pet_char_voyage", L"小美"},
      {"pet_char_xianjian", L"剑仙"},
      {"pet_char_jiaojiao", L"蕉蕉"},
      {"pet_char_blackcat", L"墨墨"},
      {"pet_char_philosopher", L"老哲"},
      {"pet_char_mech", L"布里茨"},
      {"pet_char_gufeng", L"古风"},
      {"pet_menu_idle", L"待机"},
      {"pet_menu_close", L"关闭"},
      {"pet_tray_show", L"显示宠物"},
      {"pet_tray_hide", L"隐藏宠物"},
      {"pet_wait_hoodie", L"趴着打游戏"},
      {"pet_wait_voyage", L"捉蝴蝶"},
      {"pet_wait_xianjian", L"树下小憩"},
      {"pet_wait_jiaojiao", L"抱香蕉"},
      {"pet_wait_blackcat", L"舔爪洗脸"},
      {"pet_wait_philosopher", L"研读卷轴"},
      {"pet_wait_mech", L"蒸汽泄压"},
      {"pet_wait_generic", L"休息一下"},
      {"pet_menu_hint", L"右键我可以打开菜单哦"},
      // 宠物 Dock 工具位短标签（与菜单相邻，此前写死中文）。
      {"pet_dock_note", L"笔记"},
      {"pet_dock_record", L"录屏"},
      {"pet_dock_calculator", L"计算"},
      {"pet_dock_totp", L"验证器"},
      {"pet_dock_ssh", L"终端"},
      {"pet_dock_folder", L"文件夹"},
      // i18n 第一批（审计 #24）：mist_msg 按钮/默认标题。ok/cancel/delete
      // 沿用既有键；yes/no 为 YesNoCancel 的「否」位与通用是/否。
      {"yes", L"是"},
      {"no", L"否"},
      {"msg_default_title", L"提示"},
      {"prompt_default_title", L"输入"},
      // 托盘菜单（app.cpp）。
      {"tray_open_settings", L"打开设置"},
      {"tray_collapse_expand_all", L"折叠/展开所有分区"},
      {"tray_record_resume", L"继续录屏"},
      {"tray_record_stop", L"停止录屏"},
      {"tray_authenticator", L"验证器"},
      {"tray_authenticator_add", L"添加验证器…"},
      {"tray_authenticator_account", L"验证器云同步账号…"},
      {"tray_extensions", L"扩展功能"},
      {"tray_guide", L"使用说明"},
      {"tray_about", L"关于"},
      {"tray_dev_build", L"源码版"},
      // 分区菜单（fence_window.cpp）。
      {"fence_options", L"选项 (设置)"},
      {"fence_auto_hide", L"离开自动折叠"},
      {"fence_fade_idle", L"离开时淡化"},
      {"fence_filter", L"筛选图标…"},
      {"fence_portal_set", L"设为门户文件夹…"},
      {"fence_portal_change", L"更换门户文件夹…"},
      {"fence_portal_clear", L"取消门户"},
      {"fence_portal_up", L"上一级"},
      {"fence_portal_root", L"回到根目录"},
      {"fence_page", L"所在页面"},
      {"fence_show_title", L"显示标题栏"},
      {"fence_tab_join", L"合并到标签组…"},
      {"fence_tab_leave", L"脱离标签组"},
      // 图标/桌面/公共区菜单（独立文件，本批直接接线）。
      {"menu_open", L"打开"},
      {"menu_show_in_explorer", L"在资源管理器中显示"},
      {"menu_copy", L"复制"},
      {"menu_cut", L"剪切"},
      {"menu_copy_path", L"复制路径"},
      {"menu_properties", L"属性"},
      {"menu_unpin_icon", L"取消钉选"},
      {"menu_paste", L"粘贴"},
      {"menu_paste_shortcut", L"粘贴快捷方式"},
      {"menu_new_folder", L"新建文件夹"},
      {"menu_refresh", L"刷新"},
      {"menu_open_desktop_explorer", L"在资源管理器中打开桌面"},
      {"menu_personalize", L"个性化"},
      {"menu_unnamed", L"(未命名)"},
      {"menu_no_fence_on_page", L"该页无分区"},
      {"menu_new_fence", L"新建分区"},
      {"menu_align_grid", L"对齐图标到网格"},
      {"menu_zoom_in", L"放大图标"},
      {"menu_zoom_out", L"缩小图标"},
      {"menu_zoom_reset", L"图标恢复默认大小"},
      {"menu_open_desknote", L"用便签记事打开"},
  };
  return m;
}

const std::unordered_map<std::string, std::wstring>& MapEn() {
  static const std::unordered_map<std::string, std::wstring> m = {
      {"settings", L"Settings"},
      {"notes", L"Notes"},
      {"search", L"File search"},
      {"screenshot", L"Screenshot"},
      {"record", L"Record on/off"},
      {"updates", L"Check for updates"},
      {"peek", L"Peek fences"},
      {"toggle_fences", L"Show/hide fences"},
      {"page1", L"Page 1"},
      {"page2", L"Page 2"},
      {"whitelist", L"Organize whitelist…"},
      {"autostart", L"Start with Windows"},
      {"restore_chrome", L"Restore desktop layer"},
      {"hotkey_help", L"Hotkey help"},
      {"exit", L"Exit"},
      {"language", L"Language / 语言"},
      {"calculator", L"Calculator"},
      {"page_folders", L"Page folders…"},
      {"help", L"Help"},
      {"bold", L"Bold"},
      {"italic", L"Italic"},
      {"underline", L"Underline"},
      {"add", L"Add"},
      {"delete", L"Delete"},
      {"save", L"Save"},
      {"cancel", L"Cancel"},
      {"ok", L"OK"},
      {"title", L"Title"},
      {"username", L"Username"},
      {"password", L"Password"},
      {"url", L"URL"},
      {"export", L"Export"},
      {"import", L"Import"},
      {"file", L"File"},
      {"view", L"View"},
      {"edit", L"Edit"},
      {"format", L"Format"},
      {"fence_rename", L"Rename fence…"},
      {"fence_collapse", L"Collapse"},
      {"fence_expand", L"Expand"},
      {"fence_paste", L"Paste files"},
      {"fence_style", L"Theme bundle"},
      {"theme_cloud", L"Cloud"},
      {"theme_obsidian", L"Obsidian"},
      {"theme_celadon", L"Celadon"},
      {"theme_sunset", L"Dusk Gold"},
      {"theme_navy", L"Deep Sea"},
      {"theme_liquid_glass", L"Liquid Glass"},
      {"theme_chameleon", L"Wallpaper"},
      {"fence_opacity", L"Opacity"},
      {"fence_view", L"View"},
      {"view_grid", L"Grid"},
      {"view_list", L"List"},
      {"opacity_follow", L"Follow style"},
      {"opacity_opaque", L"Opaque"},
      {"record_title", L"Screen record"},
      {"record_settings", L"Recording settings"},
      {"record_saved", L"Recording settings saved."},
      {"record_pause", L"Pause"},
      {"record_resume", L"Resume"},
      {"record_stop", L"Stop"},
      {"layout_editor", L"Layout editor"},
      {"layout_apply", L"Apply"},
      {"layout_add", L"Add fence"},
      {"layout_delete", L"Delete selected"},
      {"layout_keep_one", L"Keep at least one fence."},
      {"layout_no_system", L"System fences cannot be deleted."},
      {"layout_page_locked", L"This page is locked. Unlock it before deleting."},
      {"search_title", L"File search"},
      {"search_hint", L"File search  ·  type to search · Esc closes"},
      {"search_open", L"Open"},
      {"search_all_drives", L"Search all fixed drives"},
      {"tool_record", L"Record"},
      {"tool_calculator", L"Calculator"},
      {"notes_paste_html", L"Paste HTML as Markdown"},
      {"notes_template", L"Insert template"},
      {"hk_capture_title", L"Press a new shortcut…"},
      {"hk_capture_hint", L"Press a key combo (Esc cancels)"},
      {"hk_help_title", L"Hotkey help"},
      {"hk_help_intro", L"DeskTidy global hotkeys\n\n"},
      {"hk_help_footer",
       L"\nIn Settings → Hotkeys, click Edit to rebind.\n"
       L"Config: %LocalAppData%\\DeskTidyNative\\hotkeys.json"},
      {"hk_unbound", L"(unbound)"},
      {"hk_organize", L"Organize"},
      {"hk_toggle_fences", L"Show/hide fences"},
      {"hk_toggle_icons", L"Show/hide desktop icons"},
      {"hk_peek_fences", L"Peek fences"},
      {"hk_page_next", L"Next page"},
      {"hk_page_prev", L"Previous page"},
      {"hk_screenshot", L"Region screenshot"},
      {"hk_show_screenshot", L"Show pinned screenshots"},
      {"hk_screen_record", L"Screen record (toggle)"},
      {"hk_file_search", L"File search"},
      {"hk_calculator", L"Calculator"},
      {"hk_settings", L"Open settings"},
      {"hk_notes", L"Open DeskNote"},
      {"rename_fence", L"Rename fence"},
      {"rename_fence_label", L"New title:"},
      {"rename_page", L"Rename page"},
      {"rename_page_label", L"Page name:"},
      {"rename_item", L"Rename"},
      {"rename_item_label", L"New name:"},
      {"snap_mgr_title", L"Manage layout snapshots"},
      {"snap_delete", L"Delete"},
      {"snap_restore_ask", L"Restore this snapshot? It will overwrite the current layout; the current layout is first backed up automatically as a pre-restore snapshot you can restore back."},
      {"snap_restore_title", L"Restore snapshot"},
      {"snap_read_fail", L"Failed to read snapshot."},
      {"snap_delete_ask", L"Delete this snapshot?"},
      {"snap_delete_title", L"Delete snapshot"},
      {"snap_delete_fail", L"Delete failed."},
      {"snap_empty", L"No snapshots yet. Save a layout snapshot first."},
      {"snap_title", L"Layout snapshots"},
      {"fence_refresh", L"Refresh Fence"},
      {"fence_dissolve", L"Dissolve Fence"},
      {"fence_hide", L"Hide Fence"},
      {"menu_unpin", L"Remove from Fence"},
      {"wl_add_item", L"Add to Organize Whitelist"},
      {"wl_remove_item", L"Remove from Organize Whitelist"},
      {"menu_move_page", L"Move to Page"},
      {"notes_open_in_notepad", L"Open in Notepad"},
      // Pet right-click menu (2026-12-11 slim-down): character-name
      // header + Idle + the character's own rest activity (always
      // its own name, accent-filled while resting; Idle doubles as
      // wake). Character switching lives in Settings.
      {"pet_char_hoodie", L"Beibei"},
      {"pet_char_voyage", L"Xiaomei"},
      {"pet_char_xianjian", L"Jianxian"},
      {"pet_char_jiaojiao", L"Jiaojiao"},
      {"pet_char_blackcat", L"Momo"},
      {"pet_char_philosopher", L"Philosopher"},
      {"pet_char_mech", L"Blitz"},
      {"pet_char_gufeng", L"Gufeng"},
      {"pet_menu_idle", L"Idle"},
      {"pet_menu_close", L"Close"},
      {"pet_tray_show", L"Show pet"},
      {"pet_tray_hide", L"Hide pet"},
      {"pet_wait_hoodie", L"Game lying down"},
      {"pet_wait_voyage", L"Chase butterflies"},
      {"pet_wait_xianjian", L"Nap under the tree"},
      {"pet_wait_jiaojiao", L"Hug a banana"},
      {"pet_wait_blackcat", L"Wash face"},
      {"pet_wait_philosopher", L"Read the scroll"},
      {"pet_wait_mech", L"Vent steam"},
      {"pet_wait_generic", L"Take a rest"},
      {"pet_menu_hint", L"Right-click me to open the menu"},
      // Pet Dock tool-slot short labels (next to the menu; were
      // hard-coded Chinese).
      {"pet_dock_note", L"Notes"},
      {"pet_dock_record", L"Record"},
      {"pet_dock_calculator", L"Calc"},
      {"pet_dock_totp", L"2FA"},
      {"pet_dock_ssh", L"SSH"},
      {"pet_dock_folder", L"Folder"},
      // i18n batch 1 (audit #24): mist_msg buttons / default titles.
      // ok/cancel/delete reuse existing keys.
      {"yes", L"Yes"},
      {"no", L"No"},
      {"msg_default_title", L"Notice"},
      {"prompt_default_title", L"Input"},
      // Tray menu (app.cpp).
      {"tray_open_settings", L"Open settings"},
      {"tray_collapse_expand_all", L"Collapse/expand all fences"},
      {"tray_record_resume", L"Resume recording"},
      {"tray_record_stop", L"Stop recording"},
      {"tray_authenticator", L"Authenticator"},
      {"tray_authenticator_add", L"Add authenticator…"},
      {"tray_authenticator_account", L"Authenticator cloud account…"},
      {"tray_extensions", L"Extensions"},
      {"tray_guide", L"User guide"},
      {"tray_about", L"About"},
      {"tray_dev_build", L"source build"},
      // Fence menu (fence_window.cpp).
      {"fence_options", L"Options (Settings)"},
      {"fence_auto_hide", L"Auto-collapse on leave"},
      {"fence_fade_idle", L"Fade on leave"},
      {"fence_filter", L"Filter icons…"},
      {"fence_portal_set", L"Set as portal folder…"},
      {"fence_portal_change", L"Change portal folder…"},
      {"fence_portal_clear", L"Remove portal"},
      {"fence_portal_up", L"Up one level"},
      {"fence_portal_root", L"Back to root"},
      {"fence_page", L"Page"},
      {"fence_show_title", L"Show title bar"},
      {"fence_tab_join", L"Merge into tab group…"},
      {"fence_tab_leave", L"Leave tab group"},
      // Icon / desktop / public-area menus (wired in this batch).
      {"menu_open", L"Open"},
      {"menu_show_in_explorer", L"Show in File Explorer"},
      {"menu_copy", L"Copy"},
      {"menu_cut", L"Cut"},
      {"menu_copy_path", L"Copy path"},
      {"menu_properties", L"Properties"},
      {"menu_unpin_icon", L"Unpin"},
      {"menu_paste", L"Paste"},
      {"menu_paste_shortcut", L"Paste shortcut"},
      {"menu_new_folder", L"New folder"},
      {"menu_refresh", L"Refresh"},
      {"menu_open_desktop_explorer", L"Open desktop in File Explorer"},
      {"menu_personalize", L"Personalize"},
      {"menu_unnamed", L"(Untitled)"},
      {"menu_no_fence_on_page", L"No fences on this page"},
      {"menu_new_fence", L"New fence"},
      {"menu_align_grid", L"Align icons to grid"},
      {"menu_zoom_in", L"Larger icons"},
      {"menu_zoom_out", L"Smaller icons"},
      {"menu_zoom_reset", L"Reset icon size"},
      {"menu_open_desknote", L"Open with DeskNote"},
  };
  return m;
}

bool IsZh() { return g_lang != "en"; }

}  // namespace

void LoadLanguage() {
  g_lang = "zh";
  std::ifstream in(LangFile());
  if (!in) {
    return;
  }
  std::string line;
  std::getline(in, line);
  while (!line.empty() &&
         (line.back() == '\r' || line.back() == '\n' || line.back() == ' ')) {
    line.pop_back();
  }
  if (line == "en" || line == "zh") {
    g_lang = line;
  }
}

const char* CurrentLang() { return g_lang.c_str(); }

void SetLanguage(const char* lang) {
  if (lang && std::strcmp(lang, "en") == 0) {
    g_lang = "en";
  } else {
    g_lang = "zh";
  }
  Persist();
}

void ToggleLanguage() {
  SetLanguage(IsZh() ? "en" : "zh");
}

std::wstring Tr(const char* key) {
  if (!key || !*key) {
    return {};
  }
  const auto& map = IsZh() ? MapZh() : MapEn();
  const auto it = map.find(key);
  if (it != map.end() && !it->second.empty()) {
    return it->second;
  }
  // Missing/empty translation falls back to Chinese, never blank;
  // only a key absent from both tables surfaces as the key itself.
  if (!IsZh()) {
    const auto zh = MapZh().find(key);
    if (zh != MapZh().end() && !zh->second.empty()) {
      return zh->second;
    }
  }
  return WidenUtf8(key);
}
