#pragma once

#include <string>

// Export Markdown text into a native OpenXML .docx file (compatible with Microsoft Word and WPS Office)
// with complete headings, paragraphs, lists, code blocks, blockquotes, inline formatting, and embedded images.
// images_embedded / images_missing (optional out): unique image references
// actually copied into the package vs. referenced but not embedded
// (missing file, remote URL, copy failure). Callers must not claim
// "已完整内嵌 N 张" from the reference count alone (AUDIT2/3 导出谎报).
bool ExportMarkdownToDocx(const std::wstring& md_text,
                          const std::wstring& title,
                          const std::wstring& base_dir,
                          const std::wstring& dst_docx_path,
                          std::wstring* err = nullptr,
                          int* images_embedded = nullptr,
                          int* images_missing = nullptr);
