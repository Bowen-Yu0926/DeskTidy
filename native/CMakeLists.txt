cmake_minimum_required(VERSION 3.20)
project(DeskTidyNative LANGUAGES C CXX RC)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Static CRT (/MT, AUDIT3 P1-2): the installer ships no VC++ redist
# and a clean Win10 without one failed to start the /MD build with a
# missing-DLL error. All prebuilt deps are either in-tree (argon2,
# tweetnacl) or the WebView2 static loader, so nothing needs a
# shared CRT heap across the three processes. Debug keeps /MTd.
if(MSVC)
  set(CMAKE_MSVC_RUNTIME_LIBRARY
      "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

# ARGON2_NO_THREADS: fill lanes sequentially; hash still matches Python
# argon2-cffi (parallelism=2 defines lanes, not a wire-format change).
set(ARGON2_SOURCES
  third_party/argon2/src/argon2.c
  third_party/argon2/src/core.c
  third_party/argon2/src/encoding.c
  third_party/argon2/src/ref.c
  third_party/argon2/src/blake2/blake2b.c
)

# TweetNaCl: Ed25519 verify only (update manifest signatures). The no-random
# shim aborts on randombytes so the signing path cannot be reached at runtime.
set(TWEETNACL_SOURCES
  third_party/tweetnacl/tweetnacl.c
  third_party/tweetnacl/tweetnacl_no_random.c
)

add_executable(desktidy_native WIN32
  src/main.cpp
  src/log.cpp
  src/app.cpp
  src/desktop_shell.cpp
  src/fence_window.cpp
  src/settings_window.cpp
  src/layout.cpp
  src/python_layout_sync.cpp
  src/desktop_items.cpp
  src/desktop_item_identity.cpp
  src/namespace_icons.cpp
  src/brand_mark.cpp
  src/pin_store.cpp
  src/rule_store.cpp
  src/rules_editor.cpp
  src/ole_drag.cpp
  src/organize.cpp
  src/dock_window.cpp
  src/dynamic_island.cpp
  src/pet_window.cpp
  src/desknote_launch.cpp
  src/deskterm_launch.cpp
  src/mist_msg.cpp
  src/desktop_watch.cpp
  src/prompt_text.cpp
  src/autostart.cpp
  src/instance_lock.cpp
  src/paths_util.cpp
  src/snapshot.cpp
  src/shell_verbs.cpp
  src/public_host.cpp
  src/float_placements.cpp
  src/search_window.cpp
  src/tools_misc.cpp
  src/tool_paths.cpp
  src/capture_overlay.cpp
  src/pinned_image.cpp
  src/first_run.cpp
  src/hotkey_help.cpp
  src/hotkey_helper.cpp
  src/hotkey_relay.cpp
  src/hotkey_store.cpp
  src/fence_style.cpp
  src/whitelist.cpp
  src/snapshot_ui.cpp
  src/mist_webview.cpp
  src/display_geom.cpp
  src/i18n.cpp
  src/shell_icons.cpp
  src/page_folders.cpp
  src/organize_suppress.cpp
  src/app_prefs.cpp
  src/ui_theme.cpp
  src/desktop_dblclick.cpp
  src/screen_record.cpp
  src/ffmpeg_fetch.cpp
  src/fence_region_overlay.cpp
  src/update_check.cpp
  src/update_json.cpp
  src/update_verify.cpp
  src/shell_clipboard.cpp
  src/icon_actions.cpp
  src/shell_context_menu.cpp
  src/toast.cpp
  src/help_center.cpp
  src/native_cleanup.cpp
  src/fence_keys.cpp
  src/layout_editor.cpp
  src/pet_lines.cpp
  src/cli_ipc.cpp
  src/file_assoc.cpp
  src/docx_export.cpp
  src/vault_http.cpp
  src/vault_crypto.cpp
  src/vault_totp_http.cpp
  src/totp.cpp
  src/totp_widget.cpp
  src/totp_add_dialog.cpp
  src/totp_qr_export.cpp
  third_party/qrcodegen/qrcodegen.cpp
  src/version.rc
  src/desktidy_icon.rc
  ${ARGON2_SOURCES}
  ${TWEETNACL_SOURCES}
)

# Standalone DeskNote (sibling of desktidy_native.exe).
add_executable(deskNote WIN32
  src/desknote_main.cpp
  src/docx_export.cpp
  src/desknote_launch.cpp
  src/mist_msg.cpp
  src/elevated_save.cpp
  src/file_assoc.cpp
  src/notes_window.cpp
  src/notes_webview.cpp
  src/notes_library.cpp
  src/markdown_preview.cpp
  src/desknote_help.cpp
  src/mist_webview.cpp
  src/ole_drag.cpp
  src/paths_util.cpp
  src/prompt_text.cpp
  src/i18n.cpp
  src/app_prefs.cpp
  src/ui_theme.cpp
  src/tool_paths.cpp
  src/desktop_shell.cpp
  src/display_geom.cpp
  src/vault_http.cpp
  src/vault_crypto.cpp
  src/notes_cloud_sync.cpp
  ${ARGON2_SOURCES}
  src/log.cpp
  src/desknote_version.rc
  src/toast.cpp
  src/desknote_icon.rc
)

target_include_directories(deskNote PRIVATE
  src
  ${CMAKE_CURRENT_SOURCE_DIR}/third_party/webview2-include
  ${CMAKE_CURRENT_SOURCE_DIR}/third_party/argon2/include
  ${CMAKE_CURRENT_SOURCE_DIR}/third_party/argon2/src
)
target_compile_definitions(deskNote PRIVATE
  UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX ARGON2_NO_THREADS)
target_link_libraries(deskNote PRIVATE
  user32 gdi32 shell32 ole32 oleaut32 uuid comctl32 advapi32 crypt32
  gdiplus comdlg32 uxtheme version propsys winhttp bcrypt
  ${CMAKE_CURRENT_SOURCE_DIR}/third_party/webview2-x64/WebView2LoaderStatic.lib
)
set_target_properties(deskNote PROPERTIES OUTPUT_NAME "deskNote")
if(MSVC)
  target_compile_options(deskNote PRIVATE /W4 /permissive- /utf-8)
endif()

# Ensure deskNote.exe lands next to desktidy_native.exe.
add_custom_command(TARGET deskNote POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E make_directory
          $<TARGET_FILE_DIR:desktidy_native>
  COMMAND ${CMAKE_COMMAND} -E make_directory
          $<TARGET_FILE_DIR:desktidy_native>/assets/md_preview/vendor
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          $<TARGET_FILE:deskNote>
          $<TARGET_FILE_DIR:desktidy_native>/deskNote.exe
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_CURRENT_SOURCE_DIR}/assets/md_preview/wysiwyg_native.html
          $<TARGET_FILE_DIR:desktidy_native>/assets/md_preview/wysiwyg_native.html
  # DeskNote WYSIWYG editor (Milkdown Crepe) — built by native/tools/build_crepe.js.
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_CURRENT_SOURCE_DIR}/assets/md_preview/vendor/desknote-editor.js
          $<TARGET_FILE_DIR:desktidy_native>/assets/md_preview/vendor/desknote-editor.js
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_CURRENT_SOURCE_DIR}/assets/md_preview/vendor/desknote-editor.css
          $<TARGET_FILE_DIR:desktidy_native>/assets/md_preview/vendor/desknote-editor.css
  COMMAND ${CMAKE_COMMAND} -E make_directory
          $<TARGET_FILE_DIR:desktidy_native>/assets/online_notes
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_CURRENT_SOURCE_DIR}/assets/online_notes/notes_library.html
          $<TARGET_FILE_DIR:desktidy_native>/assets/online_notes/notes_library.html
  COMMAND ${CMAKE_COMMAND} -E make_directory
          $<TARGET_FILE_DIR:desktidy_native>/assets/dialogs
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_CURRENT_SOURCE_DIR}/assets/dialogs/confirm.html
          $<TARGET_FILE_DIR:desktidy_native>/assets/dialogs/confirm.html
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_CURRENT_SOURCE_DIR}/assets/dialogs/account_login.html
          $<TARGET_FILE_DIR:desktidy_native>/assets/dialogs/account_login.html
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_CURRENT_SOURCE_DIR}/assets/dialogs/totp_account.html
          $<TARGET_FILE_DIR:desktidy_native>/assets/dialogs/totp_account.html
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_CURRENT_SOURCE_DIR}/assets/dialogs/totp_add.html
          $<TARGET_FILE_DIR:desktidy_native>/assets/dialogs/totp_add.html
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_CURRENT_SOURCE_DIR}/assets/dialogs/jsQR.js
          $<TARGET_FILE_DIR:desktidy_native>/assets/dialogs/jsQR.js
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_CURRENT_SOURCE_DIR}/assets/dialogs/desknote_templates.html
          $<TARGET_FILE_DIR:desktidy_native>/assets/dialogs/desknote_templates.html
  COMMENT "Copy deskNote.exe + mist dialog assets next to desktidy_native"
)

# Standalone DeskTerm (SSH terminal, sibling of desktidy_native.exe).
# 独立进程隔离：xterm.js/ConPTY/ssh.exe/主机存储全在此进程内，
# 主程序只留设置开关 + 入口 + 拉起聚焦（deskterm_launch.cpp），
# 终端未启动时主程序零线程、零 WebView、零轮询。
add_executable(deskTerm WIN32
  src/deskterm_main.cpp
  src/deskterm_launch.cpp
  src/desknote_launch.cpp
  src/ssh_terminal_window.cpp
  src/ssh_sftp.cpp
  src/ssh_store.cpp
  src/ssh_sync.cpp
  # 私钥同步复用 star-nav 登录态：共享会话文件 + Bearer token 现取
  # （与 DeskNote 同口径链接 vault_http/vault_crypto，不另造登录）。
  src/vault_http.cpp
  src/vault_crypto.cpp
  ${ARGON2_SOURCES}
  src/mist_msg.cpp
  src/mist_webview.cpp
  src/prompt_text.cpp
  src/display_geom.cpp
  src/paths_util.cpp
  src/i18n.cpp
  src/app_prefs.cpp
  src/ui_theme.cpp
  src/fence_style.cpp
  # Save-failure toast drain (AUDIT5 part1): toast.cpp needs
  # desktop_shell.cpp's overlay seating helpers.
  src/toast.cpp
  src/desktop_shell.cpp
  src/log.cpp
  src/deskterm_version.rc
  src/deskterm_icon.rc
)

target_include_directories(deskTerm PRIVATE
  src
  ${CMAKE_CURRENT_SOURCE_DIR}/third_party/webview2-include
  ${CMAKE_CURRENT_SOURCE_DIR}/third_party/argon2/include
  ${CMAKE_CURRENT_SOURCE_DIR}/third_party/argon2/src
)
target_compile_definitions(deskTerm PRIVATE
  UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX ARGON2_NO_THREADS)
target_link_libraries(deskTerm PRIVATE
  user32 gdi32 shell32 ole32 oleaut32 uuid comctl32 advapi32 crypt32
  gdiplus comdlg32 uxtheme version propsys bcrypt dwmapi winhttp ws2_32
  ${CMAKE_CURRENT_SOURCE_DIR}/third_party/webview2-x64/WebView2LoaderStatic.lib
)
set_target_properties(deskTerm PROPERTIES OUTPUT_NAME "deskTerm")
if(MSVC)
  target_compile_options(deskTerm PRIVATE /W4 /permissive- /utf-8)
endif()

# Ensure deskTerm.exe + ssh assets land next to desktidy_native.exe.
add_custom_command(TARGET deskTerm POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E make_directory
          $<TARGET_FILE_DIR:desktidy_native>/assets/ssh/vendor
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          $<TARGET_FILE:deskTerm>
          $<TARGET_FILE_DIR:desktidy_native>/deskTerm.exe
  # Loose deskTerm icon next to the exe (same pattern as
  # desknote_icon.ico): the installer ships Release/assets/*, so
  # {app}\assets\deskterm_icon.ico is available for shortcuts.
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_CURRENT_SOURCE_DIR}/../assets/deskterm_icon.ico
          $<TARGET_FILE_DIR:desktidy_native>/assets/deskterm_icon.ico
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_CURRENT_SOURCE_DIR}/assets/ssh/terminal.html
          $<TARGET_FILE_DIR:desktidy_native>/assets/ssh/terminal.html
  COMMAND ${CMAKE_COMMAND} -E copy_directory
          ${CMAKE_CURRENT_SOURCE_DIR}/assets/ssh/vendor
          $<TARGET_FILE_DIR:desktidy_native>/assets/ssh/vendor
  # Mist 确认框（关窗确认）与 DeskNote 共用 dialogs 资产；与 deskNote/
  # desktidy 的 POST_BUILD 复制同一批文件，靠 add_dependencies 串行化。
  COMMAND ${CMAKE_COMMAND} -E make_directory
          $<TARGET_FILE_DIR:desktidy_native>/assets/dialogs
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_CURRENT_SOURCE_DIR}/assets/dialogs/confirm.html
          $<TARGET_FILE_DIR:desktidy_native>/assets/dialogs/confirm.html
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_CURRENT_SOURCE_DIR}/assets/dialogs/prompt.html
          $<TARGET_FILE_DIR:desktidy_native>/assets/dialogs/prompt.html
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_CURRENT_SOURCE_DIR}/assets/dialogs/account_login.html
          $<TARGET_FILE_DIR:desktidy_native>/assets/dialogs/account_login.html
  COMMENT "Copy deskTerm.exe + ssh assets next to desktidy_native"
)

target_include_directories(desktidy_native PRIVATE
  src
  ${CMAKE_CURRENT_SOURCE_DIR}/third_party/webview2-include
  ${CMAKE_CURRENT_SOURCE_DIR}/third_party/argon2/include
  ${CMAKE_CURRENT_SOURCE_DIR}/third_party/argon2/src
)
target_compile_definitions(desktidy_native PRIVATE
  UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX ARGON2_NO_THREADS)
target_link_libraries(desktidy_native PRIVATE
  user32 gdi32 shell32 ole32 oleaut32 uuid comctl32 advapi32
  gdiplus comdlg32 crypt32 winhttp bcrypt msimg32 version propsys wtsapi32
  ${CMAKE_CURRENT_SOURCE_DIR}/third_party/webview2-x64/WebView2LoaderStatic.lib
)

# longPathAware manifest (AUDIT4 P1-6): merge src/app.manifest into all
# three executables. /MANIFESTINPUT is generator-independent (VS and
# Ninja+MSVC both honour it); listing the .manifest as a source is not.
if(MSVC)
  foreach(_dt_target desktidy_native deskNote deskTerm)
    target_link_options(${_dt_target} PRIVATE
      "/MANIFESTINPUT:${CMAKE_CURRENT_SOURCE_DIR}/src/app.manifest")
  endforeach()
endif()

# 避免 desktidy_native 与 deskNote 的 POST_BUILD 并发复制相同资产文件引发共享冲突
add_dependencies(desktidy_native deskNote deskTerm)

add_custom_command(TARGET desktidy_native POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E make_directory
          $<TARGET_FILE_DIR:desktidy_native>/assets/md_preview/vendor
  COMMAND ${CMAKE_COMMAND} -E make_directory
          $<TARGET_FILE_DIR:desktidy_native>/assets/pets
  COMMAND ${CMAKE_COMMAND} -E make_directory
          $<TARGET_FILE_DIR:desktidy_native>/assets/settings
  COMMAND ${CMAKE_COMMAND} -E make_directory
          $<TARGET_FILE_DIR:desktidy_native>/assets/dialogs
  COMMAND ${CMAKE_COMMAND} -E make_directory
          $<TARGET_FILE_DIR:desktidy_native>/assets/overlays
  COMMAND ${CMAKE_COMMAND} -E make_directory
          $<TARGET_FILE_DIR:desktidy_native>/assets/ornaments
  COMMAND ${CMAKE_COMMAND} -E make_directory
          $<TARGET_FILE_DIR:desktidy_native>/assets
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_CURRENT_SOURCE_DIR}/../assets/desknote_icon.ico
          $<TARGET_FILE_DIR:desktidy_native>/assets/desknote_icon.ico
  COMMAND ${CMAKE_COMMAND} -E make_directory
          $<TARGET_FILE_DIR:desktidy_native>/docs
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_CURRENT_SOURCE_DIR}/assets/md_preview/wysiwyg_native.html
          $<TARGET_FILE_DIR:desktidy_native>/assets/md_preview/wysiwyg_native.html
  # DeskNote WYSIWYG editor (Milkdown Crepe) — built by native/tools/build_crepe.js.
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_CURRENT_SOURCE_DIR}/assets/md_preview/vendor/desknote-editor.js
          $<TARGET_FILE_DIR:desktidy_native>/assets/md_preview/vendor/desknote-editor.js
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_CURRENT_SOURCE_DIR}/assets/md_preview/vendor/desknote-editor.css
          $<TARGET_FILE_DIR:desktidy_native>/assets/md_preview/vendor/desknote-editor.css
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_CURRENT_SOURCE_DIR}/assets/md_preview/viewer_native.html
          $<TARGET_FILE_DIR:desktidy_native>/assets/md_preview/viewer_native.html
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_CURRENT_SOURCE_DIR}/assets/md_preview/bridge_native.js
          $<TARGET_FILE_DIR:desktidy_native>/assets/md_preview/bridge_native.js
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_CURRENT_SOURCE_DIR}/assets/md_preview/theme-light.css
          $<TARGET_FILE_DIR:desktidy_native>/assets/md_preview/theme-light.css
  COMMAND ${CMAKE_COMMAND} -E copy_directory
          ${CMAKE_CURRENT_SOURCE_DIR}/../assets/md_preview/vendor
          $<TARGET_FILE_DIR:desktidy_native>/assets/md_preview/vendor
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_CURRENT_SOURCE_DIR}/assets/settings/settings.html
          $<TARGET_FILE_DIR:desktidy_native>/assets/settings/settings.html
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_CURRENT_SOURCE_DIR}/assets/dialogs/whitelist.html
          $<TARGET_FILE_DIR:desktidy_native>/assets/dialogs/whitelist.html
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_CURRENT_SOURCE_DIR}/assets/dialogs/rules.html
          $<TARGET_FILE_DIR:desktidy_native>/assets/dialogs/rules.html
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_CURRENT_SOURCE_DIR}/assets/dialogs/snapshot.html
          $<TARGET_FILE_DIR:desktidy_native>/assets/dialogs/snapshot.html
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_CURRENT_SOURCE_DIR}/assets/dialogs/prompt.html
          $<TARGET_FILE_DIR:desktidy_native>/assets/dialogs/prompt.html
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_CURRENT_SOURCE_DIR}/assets/dialogs/confirm.html
          $<TARGET_FILE_DIR:desktidy_native>/assets/dialogs/confirm.html
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_CURRENT_SOURCE_DIR}/assets/dialogs/pick_list.html
          $<TARGET_FILE_DIR:desktidy_native>/assets/dialogs/pick_list.html
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_CURRENT_SOURCE_DIR}/assets/dialogs/page_folders.html
          $<TARGET_FILE_DIR:desktidy_native>/assets/dialogs/page_folders.html
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_CURRENT_SOURCE_DIR}/assets/dialogs/record_cfg.html
          $<TARGET_FILE_DIR:desktidy_native>/assets/dialogs/record_cfg.html
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_CURRENT_SOURCE_DIR}/assets/dialogs/record_done.html
          $<TARGET_FILE_DIR:desktidy_native>/assets/dialogs/record_done.html
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_CURRENT_SOURCE_DIR}/assets/dialogs/help.html
          $<TARGET_FILE_DIR:desktidy_native>/assets/dialogs/help.html
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_CURRENT_SOURCE_DIR}/assets/dialogs/notes_find.html
          $<TARGET_FILE_DIR:desktidy_native>/assets/dialogs/notes_find.html
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_CURRENT_SOURCE_DIR}/assets/dialogs/desknote_help_zh.html
          $<TARGET_FILE_DIR:desktidy_native>/assets/dialogs/desknote_help_zh.html
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_CURRENT_SOURCE_DIR}/assets/dialogs/desknote_help_en.html
          $<TARGET_FILE_DIR:desktidy_native>/assets/dialogs/desknote_help_en.html
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_CURRENT_SOURCE_DIR}/assets/dialogs/help_manual_chapters.html
          $<TARGET_FILE_DIR:desktidy_native>/assets/dialogs/help_manual_chapters.html
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_CURRENT_SOURCE_DIR}/assets/dialogs/account_login.html
          $<TARGET_FILE_DIR:desktidy_native>/assets/dialogs/account_login.html
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_CURRENT_SOURCE_DIR}/assets/dialogs/totp_account.html
          $<TARGET_FILE_DIR:desktidy_native>/assets/dialogs/totp_account.html
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_CURRENT_SOURCE_DIR}/assets/dialogs/totp_add.html
          $<TARGET_FILE_DIR:desktidy_native>/assets/dialogs/totp_add.html
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_CURRENT_SOURCE_DIR}/assets/dialogs/jsQR.js
          $<TARGET_FILE_DIR:desktidy_native>/assets/dialogs/jsQR.js
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_CURRENT_SOURCE_DIR}/assets/dialogs/desknote_templates.html
          $<TARGET_FILE_DIR:desktidy_native>/assets/dialogs/desknote_templates.html
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_CURRENT_SOURCE_DIR}/../docs/desktidy.html
          $<TARGET_FILE_DIR:desktidy_native>/docs/desktidy.html
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_CURRENT_SOURCE_DIR}/../docs/desknote.html
          $<TARGET_FILE_DIR:desktidy_native>/docs/desknote.html
  COMMAND ${CMAKE_COMMAND} -E copy_directory
          ${CMAKE_CURRENT_SOURCE_DIR}/../docs/images
          $<TARGET_FILE_DIR:desktidy_native>/docs/images
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_CURRENT_SOURCE_DIR}/assets/overlays/search.html
          $<TARGET_FILE_DIR:desktidy_native>/assets/overlays/search.html
  COMMAND ${CMAKE_COMMAND} -E copy_directory
          ${CMAKE_CURRENT_SOURCE_DIR}/assets/pets
          $<TARGET_FILE_DIR:desktidy_native>/assets/pets
  # 成套主题饰品 PNG（installer 整目录 recursesubdirs 随装，前提是这里
  # 先拷进 build/Release/assets）。
  COMMAND ${CMAKE_COMMAND} -E copy_directory
          ${CMAKE_CURRENT_SOURCE_DIR}/assets/ornaments
          $<TARGET_FILE_DIR:desktidy_native>/assets/ornaments
  COMMAND ${CMAKE_COMMAND} -E touch
          $<TARGET_FILE_DIR:desktidy_native>/desktidy_dev.marker
)

if(MSVC)
  target_compile_options(desktidy_native PRIVATE /W4 /permissive- /utf-8)
endif()

# Headless geometry unit tests (no Win32 UI).
add_executable(test_layout_geom
  tests/test_layout_geom.cpp
  src/layout.cpp
  src/display_geom.cpp
  src/log.cpp
  src/paths_util.cpp
)
target_include_directories(test_layout_geom PRIVATE src)
target_compile_definitions(test_layout_geom PRIVATE
  UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(test_layout_geom PRIVATE
  user32 gdi32 shell32 ole32 advapi32)
if(MSVC)
  target_compile_options(test_layout_geom PRIVATE /W4 /permissive- /utf-8)
endif()

add_executable(test_desktop_item_identity
  tests/test_desktop_item_identity.cpp
  src/desktop_item_identity.cpp
)
target_include_directories(test_desktop_item_identity PRIVATE src)
target_compile_definitions(test_desktop_item_identity PRIVATE
  UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)

# Release-asset parsing (hand-rolled JSON scanner). No network: feeds the exact
# response shape GitHub returns, nested "uploader" object included.
add_executable(test_update_asset
  tests/test_update_asset.cpp
  src/update_json.cpp
  src/paths_util.cpp
  src/log.cpp
)
target_include_directories(test_update_asset PRIVATE src)
target_compile_definitions(test_update_asset PRIVATE
  UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(test_update_asset PRIVATE user32 shell32 ole32 advapi32)
if(MSVC)
  target_compile_options(test_update_asset PRIVATE /W4 /permissive- /utf-8)
endif()
if(MSVC)
  target_compile_options(test_desktop_item_identity PRIVATE /W4 /permissive- /utf-8)
endif()

add_executable(test_json_unescape
  tests/t_unesc.cpp
  src/paths_util.cpp
  src/log.cpp
)
target_include_directories(test_json_unescape PRIVATE src)
target_compile_definitions(test_json_unescape PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
if(MSVC)
  target_compile_options(test_json_unescape PRIVATE /utf-8)
endif()
target_link_libraries(test_json_unescape PRIVATE user32 shell32 ole32 advapi32)

add_executable(test_elevated_write
  tests/test_elevated_write.cpp
  src/elevated_save.cpp
  src/paths_util.cpp
  src/log.cpp
)
target_include_directories(test_elevated_write PRIVATE src)
target_compile_definitions(test_elevated_write PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(test_elevated_write PRIVATE user32 shell32 ole32 advapi32 bcrypt)
if(MSVC)
  target_compile_options(test_elevated_write PRIVATE /W4 /permissive- /utf-8)
endif()

# Elevated pending binding (AUDIT3 P0-2): elevated_pending_guard.h is
# header-only pure logic (SHA-256 commitment, freshness, dangerous
# targets), no Win32 — also runs on Linux:
#   g++ -std=c++17 -I native/src native/tests/test_elevated_pending_guard.cpp
add_executable(test_elevated_pending_guard
  tests/test_elevated_pending_guard.cpp
)
target_include_directories(test_elevated_pending_guard PRIVATE src)
target_compile_definitions(test_elevated_pending_guard PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
if(MSVC)
  target_compile_options(test_elevated_pending_guard PRIVATE /W4 /permissive- /utf-8)
endif()

add_executable(test_docx_export
  tests/test_docx_export.cpp
  src/docx_export.cpp
  src/paths_util.cpp
  src/log.cpp
)
target_include_directories(test_docx_export PRIVATE src)
target_compile_definitions(test_docx_export PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(test_docx_export PRIVATE user32 shell32 ole32 advapi32 gdiplus oleaut32 bcrypt)
if(MSVC)
  target_compile_options(test_docx_export PRIVATE /W4 /permissive- /utf-8)
endif()

# Ed25519 update-manifest verification: the trust boundary against a
# compromised release. Pure C++ (no Win32), so it runs headless in CI.
add_executable(test_update_verify
  tests/test_update_verify.cpp
  src/update_verify.cpp
  ${TWEETNACL_SOURCES}
)
target_include_directories(test_update_verify PRIVATE src)
target_compile_definitions(test_update_verify PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
if(MSVC)
  target_compile_options(test_update_verify PRIVATE /W4 /permissive- /utf-8)
endif()

# Store loaded_ok guard (audit #2): JsonTextLooksComplete + StoreLoadedGuard
# are header-only pure logic in paths_util.h, so this runs headless in CI.
add_executable(test_store_guard
  tests/test_store_guard.cpp
)
target_include_directories(test_store_guard PRIVATE src)
target_compile_definitions(test_store_guard PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
if(MSVC)
  target_compile_options(test_store_guard PRIVATE /W4 /permissive- /utf-8)
endif()

# Snapshot sidecar validation (audit P2-2): snapshot_sidecar.h is
# header-only pure logic, so this runs headless in CI.
add_executable(test_snapshot_sidecar
  tests/test_snapshot_sidecar.cpp
)
target_include_directories(test_snapshot_sidecar PRIVATE src)
target_compile_definitions(test_snapshot_sidecar PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
if(MSVC)
  target_compile_options(test_snapshot_sidecar PRIVATE /W4 /permissive- /utf-8)
endif()

# TOTP (audit #35): RFC 6238 vectors / Base32 / otpauth round-trips against
# the real src/totp.cpp (CNG HMAC via bcrypt, linked explicitly here since
# the test target does not inherit desktidy_native's link libraries).
add_executable(test_totp
  tests/test_totp.cpp
  src/totp.cpp
)
target_include_directories(test_totp PRIVATE src)
target_compile_definitions(test_totp PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(test_totp PRIVATE bcrypt)
if(MSVC)
  target_compile_options(test_totp PRIVATE /W4 /permissive- /utf-8)
endif()

# Vault session guard (P1-2 校验-请求 TOCTOU): header-only pure logic in
# vault_session_guard.h, no Win32 — also runs on Linux:
#   g++ -std=c++17 -I native/src native/tests/test_vault_session_guard.cpp
add_executable(test_vault_session_guard
  tests/test_vault_session_guard.cpp
)
target_include_directories(test_vault_session_guard PRIVATE src)
target_compile_definitions(test_vault_session_guard PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
if(MSVC)
  target_compile_options(test_vault_session_guard PRIVATE /W4 /permissive- /utf-8)
endif()

# Theme derivation (audit #35): six-preset completeness, contrast floors,
# plate hierarchy and chameleon borrowing against src/fence_style.cpp +
# header-only theme_surface.h. fence_style.cpp samples the wallpaper via
# GDI+ for chameleon, hence gdiplus; the test asserts branch coherence so
# the CI runner's wallpaper lightness does not matter.
add_executable(test_theme_derivation
  tests/test_theme_derivation.cpp
  src/fence_style.cpp
)
target_include_directories(test_theme_derivation PRIVATE src)
target_compile_definitions(test_theme_derivation PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(test_theme_derivation PRIVATE user32 gdi32 gdiplus)
if(MSVC)
  target_compile_options(test_theme_derivation PRIVATE /W4 /permissive- /utf-8)
endif()

# SSH core (ssh_core.h): host validation / argv anti-injection / store
# JSON / base64 / Win32 quoting. Header-only pure logic, no Win32 —
# also runs on Linux: g++ -std=c++17 -I native/src native/tests/test_ssh_core.cpp
add_executable(test_ssh_core
  tests/test_ssh_core.cpp
)
target_include_directories(test_ssh_core PRIVATE src)
target_compile_definitions(test_ssh_core PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
if(MSVC)
  target_compile_options(test_ssh_core PRIVATE /W4 /permissive- /utf-8)
endif()

# SSH sync (ssh_sync.h/.cpp): E2E-encrypted private-key sync — Argon2id +
# AES-256-GCM envelope, version-vector conflicts, offline queue. Real
# platform crypto (BCrypt here, OpenSSL on Linux) + fake transport.
add_executable(test_ssh_sync
  tests/test_ssh_sync.cpp
  src/ssh_sync.cpp
  src/ssh_store.cpp
  src/paths_util.cpp
  src/log.cpp
  ${ARGON2_SOURCES}
)
target_include_directories(test_ssh_sync PRIVATE
  src
  ${CMAKE_CURRENT_SOURCE_DIR}/third_party/argon2/include
  ${CMAKE_CURRENT_SOURCE_DIR}/third_party/argon2/src
)
target_compile_definitions(test_ssh_sync PRIVATE
  UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX ARGON2_NO_THREADS)
target_link_libraries(test_ssh_sync PRIVATE bcrypt crypt32 winhttp advapi32 shell32 ole32)
if(MSVC)
  target_compile_options(test_ssh_sync PRIVATE /W4 /permissive- /utf-8)
endif()

# Screen-record naming (AUDIT2 同秒覆盖): millisecond stem + existence
# uniquification. Header-only pure logic in screen_record_name.h, no
# Win32 — also runs on Linux:
#   g++ -std=c++17 -I native/src native/tests/test_screen_record_name.cpp
add_executable(test_screen_record_name
  tests/test_screen_record_name.cpp
)
target_include_directories(test_screen_record_name PRIVATE src)
target_compile_definitions(test_screen_record_name PRIVATE
  UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
if(MSVC)
  target_compile_options(test_screen_record_name PRIVATE /W4 /permissive- /utf-8)
endif()

# Security guards (AUDIT3 security batch): security_guards.h is header-only
# pure logic (WM_COPYDATA decoding, IPC token envelope + whitelists, path
# containment, zip-entry validation, WebView URI allowlists), no Win32 —
# also runs on Linux:
#   g++ -std=c++17 -I native/src native/tests/test_security_guards.cpp
add_executable(test_security_guards
  tests/test_security_guards.cpp
)
target_include_directories(test_security_guards PRIVATE src)
target_compile_definitions(test_security_guards PRIVATE
  UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
if(MSVC)
  target_compile_options(test_security_guards PRIVATE /W4 /permissive- /utf-8)
endif()

# DeskNote title model (AUDIT2/3 标题强插/清空复活/## 降级/源码往返):
# notes_title_model.h is header-only pure logic, no Win32 — also runs on
# Linux: g++ -std=c++17 -I native/src native/tests/test_notes_title_model.cpp
add_executable(test_notes_title_model
  tests/test_notes_title_model.cpp
)
target_include_directories(test_notes_title_model PRIVATE src)
target_compile_definitions(test_notes_title_model PRIVATE
  UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
if(MSVC)
  target_compile_options(test_notes_title_model PRIVATE /W4 /permissive- /utf-8)
endif()

# DeskNote text/path model (notes_window split step 1): notes_text_model.h
# is header-only pure logic, no Win32 — also runs on Linux:
#   g++ -std=c++17 -I native/src native/tests/test_notes_text_model.cpp
add_executable(test_notes_text_model
  tests/test_notes_text_model.cpp
)
target_include_directories(test_notes_text_model PRIVATE src)
target_compile_definitions(test_notes_text_model PRIVATE
  UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
if(MSVC)
  target_compile_options(test_notes_text_model PRIVATE /W4 /permissive- /utf-8)
endif()

# Pin store model (zero-test data module): pin_store_model.h is header-only
# pure logic (key normalisation, pins.json parse/serialise), no Win32 —
# also runs on Linux:
#   g++ -std=c++17 -I native/src native/tests/test_pin_store_model.cpp
add_executable(test_pin_store_model
  tests/test_pin_store_model.cpp
)
target_include_directories(test_pin_store_model PRIVATE src)
target_compile_definitions(test_pin_store_model PRIVATE
  UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
if(MSVC)
  target_compile_options(test_pin_store_model PRIVATE /W4 /permissive- /utf-8)
endif()

# App-prefs parsing (zero-test data module): app_prefs_parse.h is
# header-only pure logic (field scan, hostile int tokens), no Win32 —
# also runs on Linux:
#   g++ -std=c++17 -I native/src native/tests/test_app_prefs_parse.cpp
add_executable(test_app_prefs_parse
  tests/test_app_prefs_parse.cpp
)
target_include_directories(test_app_prefs_parse PRIVATE src)
target_compile_definitions(test_app_prefs_parse PRIVATE
  UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
if(MSVC)
  target_compile_options(test_app_prefs_parse PRIVATE /W4 /permissive- /utf-8)
endif()

# Notes cloud-sync model (zero-test data/security module):
# notes_cloud_model.h is header-only pure logic (normalisation,
# fingerprint, cross-account guards), no Win32 — also runs on Linux:
#   g++ -std=c++17 -I native/src native/tests/test_notes_cloud_model.cpp
add_executable(test_notes_cloud_model
  tests/test_notes_cloud_model.cpp
)
target_include_directories(test_notes_cloud_model PRIVATE src)
target_compile_definitions(test_notes_cloud_model PRIVATE
  UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
if(MSVC)
  target_compile_options(test_notes_cloud_model PRIVATE /W4 /permissive- /utf-8)
endif()

# Pet pack guard (AUDIT3 pet P1s): pet_pack_guard.h is header-only pure
# logic (custom-pack limits, flat-name parsing, scaled tiers, memory
# budget estimate), no Win32 — also runs on Linux:
#   g++ -std=c++17 -I native/src native/tests/test_pet_pack_guard.cpp
add_executable(test_pet_pack_guard
  tests/test_pet_pack_guard.cpp
)
target_include_directories(test_pet_pack_guard PRIVATE src)
target_compile_definitions(test_pet_pack_guard PRIVATE
  UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
if(MSVC)
  target_compile_options(test_pet_pack_guard PRIVATE /W4 /permissive- /utf-8)
endif()

# Desktop refresh guard (perf batch): desktop_refresh_guard.h is
# header-only pure logic (debounce max-wait, background-scan coalescing,
# allocation-free path identity), no Win32 — also runs on Linux:
#   g++ -std=c++17 -I native/src native/tests/test_desktop_refresh_guard.cpp
# Lifecycle/IPC/refresh guards (AUDIT4 core batch): lifecycle_guard.h +
# vault_refresh_guard.h are header-only pure logic, no Win32 — also
# runs on Linux:
#   g++ -std=c++17 -I native/src native/tests/test_lifecycle_guard.cpp
add_executable(test_lifecycle_guard
  tests/test_lifecycle_guard.cpp
)
target_include_directories(test_lifecycle_guard PRIVATE src)
target_compile_definitions(test_lifecycle_guard PRIVATE
  UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
if(MSVC)
  target_compile_options(test_lifecycle_guard PRIVATE /W4 /permissive- /utf-8)
endif()

add_executable(test_desktop_refresh_guard
  tests/test_desktop_refresh_guard.cpp
)
target_include_directories(test_desktop_refresh_guard PRIVATE src)
target_compile_definitions(test_desktop_refresh_guard PRIVATE
  UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
if(MSVC)
  target_compile_options(test_desktop_refresh_guard PRIVATE /W4 /permissive- /utf-8)
endif()

# Display geometry core (AUDIT4 A1/A2/A3/A4): display_geom_core.h is
# header-only pure logic (rescue clamp, fingerprint format, per-DPI grid
# scaling, record session decision), no Win32 — also runs on Linux:
#   g++ -std=c++17 -I native/src native/tests/test_display_geom_core.cpp
add_executable(test_display_geom_core
  tests/test_display_geom_core.cpp
)
target_include_directories(test_display_geom_core PRIVATE src)
target_compile_definitions(test_display_geom_core PRIVATE
  UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
if(MSVC)
  target_compile_options(test_display_geom_core PRIVATE /W4 /permissive- /utf-8)
endif()

# SSH output queue (AUDIT4 P1-7): ssh_output_queue.h is header-only pure
# logic (bounded queue, backpressure, no-drop), no Win32 — also runs on
# Linux: g++ -std=c++17 -I native/src native/tests/test_ssh_output_queue.cpp
add_executable(test_ssh_output_queue
  tests/test_ssh_output_queue.cpp
)
target_include_directories(test_ssh_output_queue PRIVATE src)
target_compile_definitions(test_ssh_output_queue PRIVATE
  UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
if(MSVC)
  target_compile_options(test_ssh_output_queue PRIVATE /W4 /permissive- /utf-8)
endif()

# Long-path prefixing (AUDIT4 P1-6): LongPathForWin32 is header-only pure
# logic in paths_util.h, no Win32 — also runs on Linux:
#   g++ -std=c++17 -I native/src native/tests/test_long_path.cpp
add_executable(test_long_path
  tests/test_long_path.cpp
)
target_include_directories(test_long_path PRIVATE src)
target_compile_definitions(test_long_path PRIVATE
  UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
if(MSVC)
  target_compile_options(test_long_path PRIVATE /W4 /permissive- /utf-8)
endif()

# Icon fingerprint (AUDIT4 A5): desktop_icon_fingerprint.h is header-only
# pure logic (mtime/size mix, change proof), no Win32 — also runs on
# Linux: g++ -std=c++17 -I native/src native/tests/test_desktop_icon_fingerprint.cpp
add_executable(test_desktop_icon_fingerprint
  tests/test_desktop_icon_fingerprint.cpp
)
target_include_directories(test_desktop_icon_fingerprint PRIVATE src)
target_compile_definitions(test_desktop_icon_fingerprint PRIVATE
  UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
if(MSVC)
  target_compile_options(test_desktop_icon_fingerprint PRIVATE /W4 /permissive- /utf-8)
endif()
# AUDIT5 immediate small-fix guards: pet_tick_guard.h (occlusion
# throttle), icon_reuse_guard.h (fingerprint reuse pool + layer cache
# cap), update_release_guard.h (tag binding + request-target query),
# rule_migration_guard.h (marker/save transaction) — header-only pure
# logic, no Win32 — also runs on Linux:
#   g++ -std=c++17 -I native/src native/tests/test_audit5_small_fixes.cpp
add_executable(test_audit5_small_fixes
  tests/test_audit5_small_fixes.cpp
)
target_include_directories(test_audit5_small_fixes PRIVATE src)
target_compile_definitions(test_audit5_small_fixes PRIVATE
  UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
if(MSVC)
  target_compile_options(test_audit5_small_fixes PRIVATE /W4 /permissive- /utf-8)
endif()
