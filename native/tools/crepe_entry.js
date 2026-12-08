// DeskNote WYSIWYG editor bundle.
//
// Exposes the Milkdown Crepe editor plus the pieces the shell page needs, with
// every built-in label localized to Chinese (Crepe ships English strings only
// and has no i18n layer).
import { Crepe } from '@milkdown/crepe'
import { replaceAll, getMarkdown } from '@milkdown/kit/utils'
import { listenerCtx } from '@milkdown/kit/plugin/listener'
import { commandsCtx, editorViewCtx, prosePluginsCtx } from '@milkdown/kit/core'
import {
  imageBlockSchema,
  remarkImageBlockPlugin,
} from '@milkdown/kit/component/image-block'
import {
  addBlockTypeCommand,
  imageSchema,
  paragraphSchema,
  headingSchema,
  clearTextInCurrentBlockCommand,
  selectTextNearPosCommand,
} from '@milkdown/kit/preset/commonmark'
import {
  tableSchema,
  tableHeaderRowSchema,
  tableRowSchema,
  tableHeaderSchema,
  tableCellSchema,
  addRowBeforeCommand,
  addRowAfterCommand,
  addColBeforeCommand,
  addColAfterCommand,
  setAlignCommand,
} from '@milkdown/kit/preset/gfm'
import {
  deleteRow,
  deleteColumn,
  deleteTable,
  findTable,
  TableMap,
} from '@milkdown/kit/prose/tables'
import { uploadConfig } from '@milkdown/kit/plugin/upload'
import { Plugin, PluginKey, TextSelection, AllSelection } from '@milkdown/kit/prose/state'
import { undo as pmUndo, redo as pmRedo } from '@milkdown/kit/prose/history'
import { Fragment } from '@milkdown/kit/prose/model'
import { EditorView } from '@codemirror/view'
import { HighlightStyle, syntaxHighlighting } from '@codemirror/language'
import { tags as t } from '@lezer/highlight'

import '@milkdown/crepe/theme/common/style.css'
import '@milkdown/crepe/theme/frame.css'

// Check whether the current selection sits inside a list item (ordered, bullet,
// or task list). Headings are disallowed inside list items.
function isSelectionInListItem(state) {
  if (!state || !state.selection) return false
  const checkPos = ($pos) => {
    for (let d = $pos.depth; d > 0; d--) {
      if ($pos.node(d).type.name === 'list_item') return true
    }
    return false
  }
  return checkPos(state.selection.$from) || checkPos(state.selection.$to)
}

function rangeHasHeadingInListItem(doc, from, to) {
  let found = false
  const safeFrom = Math.max(0, Math.min(doc.content.size, from))
  const safeTo = Math.max(safeFrom, Math.min(doc.content.size, to))
  doc.nodesBetween(safeFrom, safeTo, (node) => {
    if (found) return false
    if (node.type.name === 'list_item') {
      node.descendants((child) => {
        if (child.type.name === 'heading') {
          found = true
          return false
        }
        return true
      })
      return false
    }
    return true
  })
  return found
}

function trsHaveHeadingInListItem(trs, oldDoc, newDoc) {
  for (const tr of trs) {
    if (!tr.docChanged) continue
    for (let i = 0; i < tr.steps.length; i++) {
      const step = tr.steps[i]
      const map = step.getMap()
      const rem = tr.mapping.slice(i + 1)
      let hit = false
      map.forEach((_oldStart, _oldEnd, newStart, newEnd) => {
        if (hit) return
        const from = Math.max(0, rem.map(newStart, -1) - 2)
        const to = Math.min(newDoc.content.size, rem.map(newEnd, 1) + 2)
        if (rangeHasHeadingInListItem(newDoc, from, to)) {
          hit = true
        }
      })
      if (hit) return true
    }
  }
  return false
}

// 构建新表格节点：第一列默认显示「序号」及行号（1, 2, 3...），其余单元格留空
function createIndexedTable(ctx, rowsCount, colsCount) {
  const view = ctx.get(editorViewCtx)
  const schema = view.state.schema
  const pType = paragraphSchema.type(ctx)
  const headerType = tableHeaderSchema.type(ctx)
  const cellType = tableCellSchema.type(ctx)
  const headerRowType = tableHeaderRowSchema.type(ctx)
  const rowType = tableRowSchema.type(ctx)
  const tblType = tableSchema.type(ctx)

  const makeCell = (cellNodeType, text) => {
    if (text && pType && schema) {
      return cellNodeType.create(null, pType.create(null, schema.text(text)))
    }
    return cellNodeType.createAndFill()
  }

  const rows = []
  for (let i = 0; i < rowsCount; i++) {
    const isHeader = i === 0
    const cellNodeType = isHeader ? headerType : cellType
    const cells = []
    for (let j = 0; j < colsCount; j++) {
      const label = j === 0 ? (isHeader ? '序号' : String(i)) : ''
      cells.push(makeCell(cellNodeType, label))
    }
    rows.push((isHeader ? headerRowType : rowType).create(null, cells))
  }
  return tblType.create(null, rows)
}

function insertCustomTable(ctx, rows, cols) {
  const r = Math.max(1, Math.min(30, Number(rows) || 3))
  const c = Math.max(1, Math.min(20, Number(cols) || 3))
  const commands = ctx.get(commandsCtx)
  const view = ctx.get(editorViewCtx)
  const { from } = view.state.selection
  commands.call(addBlockTypeCommand.key, {
    nodeType: createIndexedTable(ctx, r, c),
  })
  commands.call(selectTextNearPosCommand.key, { pos: from })
  view.focus()
}

// 获取当前光标所在表格的行列信息
function getTableCursorInfo(view) {
  const $from = view.state.selection.$from
  const table = findTable($from)
  if (!table) return null
  const map = TableMap.get(table.node)
  let cellPos = -1
  for (let d = $from.depth; d > table.depth; d--) {
    const name = $from.node(d).type.name
    if (name === 'table_cell' || name === 'table_header') {
      cellPos = $from.before(d) - table.start
      break
    }
  }
  if (cellPos < 0) return null
  const rect = map.findCell(cellPos)
  return {
    inTable: true,
    isHeaderRow: rect.top === 0,
    rowIndex: rect.top,
    colIndex: rect.left,
    rowCount: map.height,
    colCount: map.width,
  }
}

// 若表格首列表头为「序号」，增删行后自动重新连续编号 1, 2, 3...
function renumberIndexedTable(ctx) {
  const view = ctx.get(editorViewCtx)
  const table = findTable(view.state.selection.$from)
  if (!table) return
  const map = TableMap.get(table.node)
  if (map.height <= 1 || map.width <= 0) return
  const headerCell = table.node.nodeAt(map.map[0])
  if (!headerCell || headerCell.textContent.trim() !== '序号') return

  const pType = paragraphSchema.type(ctx)
  const schema = view.state.schema
  if (!pType || !schema) return

  const updates = []
  for (let r = 1; r < map.height; r++) {
    const relPos = map.map[r * map.width]
    const cellNode = table.node.nodeAt(relPos)
    if (!cellNode) continue
    const want = String(r)
    if (cellNode.textContent.trim() !== want) {
      const absPos = table.start + relPos
      updates.push({
        from: absPos + 1,
        to: absPos + cellNode.nodeSize - 1,
        node: pType.create(null, schema.text(want)),
      })
    }
  }
  if (updates.length === 0) return
  let tr = view.state.tr
  for (let i = updates.length - 1; i >= 0; i--) {
    const u = updates[i]
    tr = tr.replaceWith(u.from, u.to, u.node)
  }
  view.dispatch(tr)
}

function runTableAction(ctx, action) {
  const view = ctx.get(editorViewCtx)
  const info = getTableCursorInfo(view)
  if (!info) return false
  const commands = ctx.get(commandsCtx)
  let ok = false
  switch (action) {
    case 'addRowBefore':
      if (info.isHeaderRow) return false
      ok = !!commands.call(addRowBeforeCommand.key)
      if (ok) renumberIndexedTable(ctx)
      break
    case 'addRowAfter':
      ok = !!commands.call(addRowAfterCommand.key)
      if (ok) renumberIndexedTable(ctx)
      break
    case 'addColBefore':
    case 'addColAfter': {
      const targetRow = info.rowIndex
      const targetCol = action === 'addColBefore' ? info.colIndex : info.colIndex + 1
      ok = !!commands.call(
        action === 'addColBefore' ? addColBeforeCommand.key : addColAfterCommand.key,
      )
      if (ok) {
        // 保持光标留在原行的新插入列，不跳回表头行
        const tbl = findTable(view.state.selection.$from)
        if (tbl) {
          const map = TableMap.get(tbl.node)
          if (targetRow >= 0 && targetRow < map.height && targetCol >= 0 && targetCol < map.width) {
            const cellRel = map.map[targetRow * map.width + targetCol]
            const targetPos = tbl.start + cellRel + 1
            const $pos = view.state.doc.resolve(Math.min(targetPos, view.state.doc.content.size))
            const sel = TextSelection.near($pos, 1)
            if (sel) view.dispatch(view.state.tr.setSelection(sel))
          }
        }
      }
      break
    }
    case 'deleteRow':
      if (info.isHeaderRow && info.rowCount > 1) return false
      if (info.rowCount <= 1) {
        ok = deleteTable(view.state, view.dispatch)
      } else {
        ok = deleteRow(view.state, view.dispatch)
        if (ok) renumberIndexedTable(ctx)
      }
      break
    case 'deleteCol':
      if (info.colCount <= 1) {
        ok = deleteTable(view.state, view.dispatch)
      } else {
        ok = deleteColumn(view.state, view.dispatch)
      }
      break
    case 'deleteTable':
      ok = deleteTable(view.state, view.dispatch)
      break
    default:
      return false
  }
  view.focus()
  return ok
}

// Insert an inline image node at the current cursor position so multiple
// images can sit side-by-side on the same line.
function insertInlineImageNode(ctx, url, alt) {
  const view = ctx.get(editorViewCtx)
  const imageType = imageSchema.type(ctx)
  const node = imageType.create({
    src: url || '',
    alt: alt || '',
    title: '',
  })
  if (!node) return
  const { state } = view
  let tr = state.tr
  if (state.selection.node && state.selection.node.type === imageType) {
    const insertPos = state.selection.to
    tr = tr.insert(insertPos, node)
    if (url) {
      tr = tr.setSelection(
        TextSelection.create(tr.doc, insertPos + node.nodeSize),
      )
    }
  } else if (state.selection.$from.parent.inlineContent) {
    tr = tr.replaceSelectionWith(node)
    if (url) {
      const afterPos = Math.min(tr.doc.content.size, tr.selection.to)
      const $after = tr.doc.resolve(afterPos)
      if ($after.parent.inlineContent) {
        tr = tr.setSelection(TextSelection.create(tr.doc, afterPos))
      }
    }
  } else {
    const pType = paragraphSchema.type(ctx)
    const pNode = pType ? pType.create(null, node) : node
    tr = tr.replaceSelectionWith(pNode)
  }
  view.dispatch(tr.scrollIntoView())
  view.focus()
}

// --- Chinese UI ------------------------------------------------------------
// Slash menu + selection toolbar labels. Crepe reads these from
// featureConfigs, so this is config rather than a patch.
const blockEditConfig = {
  textGroup: {
    label: '文本',
    text: { label: '正文' },
    h1: { label: '一级标题' },
    h2: { label: '二级标题' },
    h3: { label: '三级标题' },
    h4: { label: '四级标题' },
    h5: { label: '五级标题' },
    h6: { label: '六级标题' },
    quote: { label: '引用' },
    divider: { label: '分割线' },
  },
  listGroup: {
    label: '列表',
    bulletList: { label: '无序列表' },
    orderedList: { label: '有序列表' },
    taskList: { label: '任务列表' },
  },
  advancedGroup: {
    label: '插入',
    image: { label: '图片' },
    codeBlock: { label: '代码块' },
    table: { label: '表格' },
    math: { label: '公式' },
  },
  buildMenu: (builder) => {
    const textGroup = builder.getGroup('text')?.group
    if (textGroup && Array.isArray(textGroup.items)) {
      const headingKeys = new Set(['h1', 'h2', 'h3', 'h4', 'h5', 'h6'])
      textGroup.items.forEach((item) => {
        if (!headingKeys.has(item.key)) return
        const origRun = item.onRun
        item.onRun = (ctx) => {
          const view = ctx.get(editorViewCtx)
          if (isSelectionInListItem(view.state)) {
            ctx.get(commandsCtx).call(clearTextInCurrentBlockCommand.key)
            return
          }
          origRun(ctx)
        }
      })
    }
    const advGroup = builder.getGroup('advanced')?.group
    if (advGroup && Array.isArray(advGroup.items)) {
      const imgItem = advGroup.items.find((it) => it.key === 'image')
      if (imgItem) {
        imgItem.onRun = (ctx) => {
          ctx.get(commandsCtx).call(clearTextInCurrentBlockCommand.key)
          insertInlineImageNode(ctx, '', '')
        }
      }
      const tableItem = advGroup.items.find((it) => it.key === 'table')
      if (tableItem) {
        tableItem.onRun = (ctx) => {
          const commands = ctx.get(commandsCtx)
          const view = ctx.get(editorViewCtx)
          commands.call(clearTextInCurrentBlockCommand.key)
          if (typeof window !== 'undefined' && window.__desknoteOpenTablePicker) {
            let anchorRect = null
            try {
              const coords = view.coordsAtPos(view.state.selection.from)
              anchorRect = {
                left: coords.left,
                top: coords.top,
                right: coords.right,
                bottom: coords.bottom,
              }
            } catch (_) {}
            window.__desknoteOpenTablePicker(anchorRect)
          } else {
            insertCustomTable(ctx, 3, 3)
          }
        }
      }
    }
  },
}

const toolbarConfig = {
  boldLabel: '加粗',
  codeLabel: '行内代码',
  italicLabel: '斜体',
  linkLabel: '链接',
  strikethroughLabel: '删除线',
  latexLabel: '公式',
  aiLabel: 'AI',
}

// Fixed top bar (DingTalk-doc style). Crepe ships English heading labels only.
const topBarConfig = {
  headingOptions: [
    { label: '正文', level: null },
    { label: '标题 1', level: 1 },
    { label: '标题 2', level: 2 },
    { label: '标题 3', level: 3 },
    { label: '标题 4', level: 4 },
    { label: '标题 5', level: 5 },
    { label: '标题 6', level: 6 },
  ],
  buildTopBar: (builder) => {
    // Disallow turning list-item body text into headings from the top bar.
    const headingGroup = builder.getGroup('heading')?.group
    if (headingGroup && Array.isArray(headingGroup.items)) {
      const selectorItem = headingGroup.items.find(
        (it) => it.key === 'heading-selector',
      )
      const opts = selectorItem?.selector?.options
      if (Array.isArray(opts)) {
        opts.forEach((opt) => {
          const origSelect = opt.onSelect
          opt.onSelect = (ctx) => {
            const view = ctx.get(editorViewCtx)
            if (isSelectionInListItem(view.state)) return
            const scroller = document.getElementById('editor')
            const prevScroll = scroller ? scroller.scrollTop : 0
            origSelect(ctx)
            if (scroller) {
              scroller.scrollTop = prevScroll
              requestAnimationFrame(() => {
                scroller.scrollTop = prevScroll
              })
            }
          }
        })
      }
    }
    // Insert inline images so multiple images can share the same line.
    const insertGroup = builder.getGroup('insert')?.group
    if (insertGroup && Array.isArray(insertGroup.items)) {
      const imgItem = insertGroup.items.find((it) => it.key === 'image')
      if (imgItem) {
        imgItem.onRun = (ctx) => {
          insertInlineImageNode(ctx, '', '')
        }
      }
      const tableItem = insertGroup.items.find((it) => it.key === 'table')
      if (tableItem) {
        tableItem.onRun = (ctx) => {
          if (typeof window !== 'undefined' && window.__desknoteOpenTablePicker) {
            const btnEl = document.querySelector(
              '#editor .milkdown-top-bar .top-bar-item[data-tip="插入表格"]',
            )
            const rect = btnEl ? btnEl.getBoundingClientRect() : null
            window.__desknoteOpenTablePicker(rect)
          } else {
            insertCustomTable(ctx, 3, 3)
          }
        }
      }
    }
  },
}

// CSS 变量驱动的 CodeMirror 主题：自动适配亮色（GitHub Light 高对比）与暗色（GitHub Dark）
const deskNoteCodeTheme = EditorView.theme({
  '&': {
    color: 'var(--cm-fg, #24292f)',
    backgroundColor: 'transparent',
  },
  '.cm-content': {
    caretColor: 'var(--cm-caret, #1f6bff)',
    color: 'var(--cm-fg, #24292f)',
  },
  '.cm-cursor, .cm-dropCursor': {
    borderLeftColor: 'var(--cm-caret, #1f6bff)',
    borderLeftWidth: '2px',
  },
  '&.cm-focused > .cm-scroller > .cm-selectionLayer .cm-selectionBackground, .cm-selectionBackground, .cm-content ::selection': {
    backgroundColor: 'var(--cm-selection, rgba(31, 107, 255, 0.16))',
  },
  '.cm-activeLine': {
    backgroundColor: 'var(--cm-active-line, rgba(15, 23, 42, 0.035))',
  },
  '.cm-gutters': {
    backgroundColor: 'transparent',
    color: 'var(--cm-gutter, #8c959f)',
    borderRight: 'none',
  },
  '.cm-activeLineGutter': {
    backgroundColor: 'transparent',
    color: 'var(--cm-gutter-active, #475569)',
  },
  '.cm-foldPlaceholder': {
    backgroundColor: 'transparent',
    border: 'none',
    color: 'var(--cm-gutter, #8c959f)',
  },
})

const deskNoteHighlightStyle = HighlightStyle.define([
  { tag: [t.keyword, t.modifier, t.controlKeyword, t.moduleKeyword, t.definitionKeyword], color: 'var(--cm-kw, #cf222e)' },
  { tag: [t.name, t.deleted, t.character, t.macroName], color: 'var(--cm-fg, #24292f)' },
  { tag: [t.function(t.variableName), t.function(t.propertyName), t.labelName], color: 'var(--cm-fn, #8250df)' },
  { tag: [t.propertyName, t.attributeName], color: 'var(--cm-prop, #0550ae)' },
  { tag: [t.color, t.constant(t.name), t.standard(t.name)], color: 'var(--cm-num, #0550ae)' },
  { tag: [t.definition(t.name), t.separator], color: 'var(--cm-fg, #24292f)' },
  { tag: [t.typeName, t.className, t.changed, t.annotation, t.self, t.namespace], color: 'var(--cm-type, #953800)' },
  { tag: [t.number, t.bool, t.null, t.atom], color: 'var(--cm-num, #0550ae)' },
  { tag: [t.operator, t.operatorKeyword, t.url, t.escape, t.regexp, t.link, t.special(t.string)], color: 'var(--cm-op, #0550ae)' },
  { tag: [t.meta, t.comment], color: 'var(--cm-comment, #6e7781)', fontStyle: 'italic' },
  { tag: t.strong, fontWeight: '600' },
  { tag: t.emphasis, fontStyle: 'italic' },
  { tag: t.strikethrough, textDecoration: 'line-through' },
  { tag: t.link, color: 'var(--cm-str, #0a3069)', textDecoration: 'underline' },
  { tag: t.heading, fontWeight: '600', color: 'var(--cm-prop, #0550ae)' },
  { tag: [t.string, t.inserted], color: 'var(--cm-str, #0a3069)' },
  { tag: t.tagName, color: 'var(--cm-tag, #116329)' },
  { tag: t.invalid, color: '#cf222e' },
])

const codeMirrorConfig = {
  theme: [deskNoteCodeTheme, syntaxHighlighting(deskNoteHighlightStyle)],
  searchPlaceholder: '搜索语言',
  noResultText: '无匹配',
  copyText: '复制',
}

const placeholderConfig = { text: '输入「/」插入内容…' }

const linkTooltipConfig = {
  editButton: '编辑',
  removeButton: '移除',
  confirmButton: '确定',
  inputPlaceholder: '粘贴或输入链接',
}

// The page is served from https://app.desknote/, so a relative `assets/x.png`
// would resolve inside the shell folder and 404. `proxyDomURL` rewrites only
// the DOM src; the node keeps the relative path, so the saved markdown is
// unchanged. It reads through a holder because the note folder changes on
// every tab switch.
function imageBlockConfig(baseHolder, onUpload) {
  const cfg = {
    blockCaptionPlaceholderText: '添加图注',
    blockUploadPlaceholderText: '或粘贴图片链接',
    inlineUploadPlaceholderText: '或粘贴图片链接',
    proxyDomURL: (url) => {
      const s = url == null ? '' : String(url)
      const base =
        baseHolder.url ||
        (typeof location !== 'undefined' && location.hostname === 'app.desknote'
          ? 'https://note.assets/'
          : '')
      if (!s || !base) return s
      if (/^(https?:|data:|file:|blob:|#)/i.test(s) || s.indexOf('://') >= 0) {
        return s
      }
      return base + s.replace(/^\.?\//, '')
    },
  }
  if (typeof onUpload === 'function') {
    cfg.onUpload = onUpload
    cfg.blockOnUpload = onUpload
    cfg.inlineOnUpload = onUpload
  }
  return cfg
}

// Resolve the ProseMirror position of the image (inline or block) that owns `el`.
function imagePosOf(ctx, view, el) {
  const host =
    el && el.closest
      ? el.closest('.milkdown-image-inline, .milkdown-image-block')
      : null
  if (!host || !view.dom.contains(host)) return -1
  const blockType = imageBlockSchema.type(ctx)
  const inlineType = imageSchema.type(ctx)
  const isImgNode = (n) =>
    n && (n.type === inlineType || n.type === blockType)
  const rawPos = view.posAtDOM(host, 0)
  if (rawPos >= 0) {
    if (isImgNode(view.state.doc.nodeAt(rawPos))) return rawPos
    if (rawPos > 0 && isImgNode(view.state.doc.nodeAt(rawPos - 1))) {
      return rawPos - 1
    }
  }
  return -1
}

export function createDeskNoteEditor(options) {
  const {
    root,
    defaultValue,
    assetBaseUrl,
    onUpload,
    onMarkdownUpdated,
    onMounted,
  } = options
  const baseHolder = { url: assetBaseUrl || '' }
  let isReady = false
  let isApplyingSetMarkdown = false

  const crepe = new Crepe({
    root,
    defaultValue: defaultValue || '',
    // TopBar is opt-in in Crepe; Toolbar (the floating bubble over a
    // selection) is on by default. DeskNote shows a fixed bar on top instead,
    // matching DingTalk docs, so swap one for the other.
    features: {
      [Crepe.Feature.TopBar]: true,
      [Crepe.Feature.Toolbar]: false,
    },
    featureConfigs: {
      [Crepe.Feature.BlockEdit]: blockEditConfig,
      [Crepe.Feature.Toolbar]: toolbarConfig,
      [Crepe.Feature.TopBar]: topBarConfig,
      [Crepe.Feature.CodeMirror]: codeMirrorConfig,
      [Crepe.Feature.Placeholder]: placeholderConfig,
      [Crepe.Feature.LinkTooltip]: linkTooltipConfig,
      [Crepe.Feature.ImageBlock]: imageBlockConfig(baseHolder, onUpload),
    },
  })

  // Keep single-image and multi-image paragraphs as inline images so multiple
  // images can sit side-by-side on the same line.
  crepe.editor.remove(remarkImageBlockPlugin)

  crepe.editor.config((ctx) => {
    // Override paste/drop image uploader to insert inline image nodes in the
    // current line instead of splitting the paragraph with a block node.
    ctx.update(uploadConfig.key, (prev) => ({
      ...prev,
      uploader: async (files, schema, uCtx, insertPos) => {
        const defaultUploader =
          typeof onUpload === 'function'
            ? onUpload
            : (file) => Promise.resolve(URL.createObjectURL(file))
        const imgs = []
        for (let i = 0; i < files.length; i++) {
          const file = files.item(i)
          if (!file || !file.type.includes('image')) continue
          imgs.push(file)
        }
        const imageType = imageSchema.type(uCtx)
        // 在异步上传前先采样插入点上下文，避免上传期间文档变化导致 insertPos 错位
        let inlineCtx = true
        try {
          const v0 = uCtx.get(editorViewCtx)
          const p0 = Math.max(0, Math.min(v0.state.doc.content.size, insertPos))
          inlineCtx = !!v0.state.doc.resolve(p0).parent.inlineContent
        } catch (_) {}
        const nodes = (
          await Promise.all(
            imgs.map(async (img) => {
              const src = await defaultUploader(img)
              if (!src) return null
              return imageType.create({
                src,
                alt: img.name || '',
                title: '',
              })
            }),
          )
        ).filter(Boolean)
        if (!nodes.length) return Fragment.empty
        if (inlineCtx) {
          return Fragment.from(nodes)
        }
        const pType = schema.nodes.paragraph
        return pType
          ? Fragment.from(pType.create(null, nodes))
          : Fragment.from(nodes)
      },
      getInsertPos: (event, uCtx, defaultInsertPos) => {
        if (event.type === 'paste') {
          const view = uCtx.get(editorViewCtx)
          return view.state.selection.to
        }
        return defaultInsertPos
      },
    }))

    // Guard plugin:
    // 1. Prevent headings inside list items (and sync .in-list-item on top bar).
    // 2. Move the caret right after newly uploaded/inserted inline images so
    //    consecutive pastes/insertions land side-by-side on the same line.
    // 3. Undo GFM email autolinks (plain "name@example.com" becoming a blue
    //    mailto link). Explicit Markdown links keep their link mark.
    const guardKey = new PluginKey('DESKNOTE_GUARD')
    const guardPlugin = new Plugin({
      key: guardKey,
      filterTransaction(tr, state) {
        if (!tr.docChanged) return true
        if (
          isSelectionInListItem(state) &&
          trsHaveHeadingInListItem([tr], state.doc, tr.doc)
        ) {
          return false
        }
        return true
      },
      appendTransaction(trs, oldState, newState) {
        const pType = newState.schema.nodes.paragraph
        let fixTr = null

        // Undo GFM autolink for bare email addresses. remark-gfm turns
        // "name@example.com" into a mailto: link while typing; DeskNote treats
        // plain email text as text. Only strip when the visible text equals the
        // mailto target (the exact shape of an autolink), so an explicit
        // [label](mailto:...) link is left alone.
        if (trs.some((tr) => tr.docChanged)) {
          const linkMark = newState.schema.marks.link
          if (linkMark) {
            newState.doc.descendants((node, pos) => {
              if (!node.isText || !node.marks || !node.marks.length) return
              const mark = node.marks.find(
                (m) => m.type === linkMark &&
                  typeof m.attrs.href === 'string' &&
                  m.attrs.href.toLowerCase().startsWith('mailto:') &&
                  m.attrs.href.slice(7) === node.text,
              )
              if (!mark) return
              if (!fixTr) fixTr = newState.tr
              fixTr.removeMark(pos, pos + node.nodeSize, mark.type)
            })
          }
        }

        // Normalize any heading that ended up inside a list_item into a paragraph.
        if (pType && trsHaveHeadingInListItem(trs, oldState.doc, newState.doc)) {
          if (!fixTr) fixTr = newState.tr
          newState.doc.descendants((node, pos) => {
            if (node.type.name === 'list_item') {
              node.descendants((child, childOffset) => {
                if (child.type.name === 'heading') {
                  fixTr.setNodeMarkup(pos + 1 + childOffset, pType, null, child.marks)
                }
                return true
              })
              return false
            }
            return true
          })
        }

        // After an interactive inline image upload/paste completes, place the
        // text cursor immediately after the image on the same line.
        if (
          isReady &&
          !isApplyingSetMarkdown &&
          trs.some((tr) => tr.docChanged)
        ) {
          let afterImgPos = -1
          for (const tr of trs) {
            if (!tr.docChanged) continue
            for (let i = 0; i < tr.steps.length; i++) {
              const step = tr.steps[i]
              const map = step.getMap()
              const remMapping = tr.mapping.slice(i + 1)
              map.forEach((oldStart, oldEnd, newStart, newEnd) => {
                if (
                  oldStart === 0 &&
                  oldEnd === oldState.doc.content.size &&
                  oldEnd > 4
                ) {
                  return
                }
                const from = remMapping.map(newStart, -1)
                const to = remMapping.map(newEnd, 1)
                newState.doc.nodesBetween(
                  Math.max(0, from),
                  Math.min(newState.doc.content.size, to),
                  (node, pos) => {
                    if (node.type.name === 'image' && node.attrs.src) {
                      // 逆向映射到 oldState 坐标再比对，避免图片前编辑导致旧图误判为新图
                      let mappedOld = pos
                      let existed = true
                      for (let t = trs.length - 1; t >= 0; t--) {
                        const mr = trs[t].mapping.invert().mapResult(mappedOld, -1)
                        if (mr.deleted) {
                          existed = false
                          break
                        }
                        mappedOld = mr.pos
                      }
                      const oldNode =
                        existed && mappedOld >= 0 && mappedOld < oldState.doc.content.size
                          ? oldState.doc.nodeAt(mappedOld)
                          : null
                      const wasSameImg =
                        oldNode &&
                        oldNode.type.name === 'image' &&
                        oldNode.attrs.src === node.attrs.src
                      if (!wasSameImg) {
                        afterImgPos = pos + node.nodeSize
                      }
                    }
                  },
                )
              })
            }
          }
          if (
            afterImgPos > 0 &&
            afterImgPos <= newState.doc.content.size &&
            newState.selection.to <= afterImgPos
          ) {
            const $after = newState.doc.resolve(afterImgPos)
            if ($after.parent.inlineContent) {
              if (!fixTr) fixTr = newState.tr
              fixTr.setSelection(
                TextSelection.create(fixTr.doc, afterImgPos),
              )
            }
          }
        }
        return fixTr
      },
      view() {
        const syncTopBar = (view) => {
          const inList = isSelectionInListItem(view.state)
          const rootEl =
            (view.dom && view.dom.closest && view.dom.closest('#editor')) ||
            document
          const topBar = rootEl.querySelector('.milkdown-top-bar')
          if (topBar) {
            topBar.classList.toggle('in-list-item', inList)
          }
        }
        return {
          update(view) {
            syncTopBar(view)
          },
        }
      },
    })
    ctx.update(prosePluginsCtx, (prev) => [...prev, guardPlugin])
  })

  if (onMarkdownUpdated) {
    crepe.on((listener) => {
      listener.markdownUpdated((_ctx, markdown) => {
        onMarkdownUpdated(markdown)
      })
    })
  }

  let pendingMd = defaultValue || ''
  let pendingApplyQueued = false

  const ready = crepe.create().then(() => {
    isReady = true
    if (onMounted) onMounted(crepe)
    return crepe
  })

  return {
    crepe,
    ready,
    isReady: () => isReady,
    getMarkdown: () => (isReady ? crepe.getMarkdown() : pendingMd),
    setMarkdown(md) {
      pendingMd = md || ''
      const apply = () => {
        pendingApplyQueued = false
        isApplyingSetMarkdown = true
        try {
          crepe.editor.action(replaceAll(pendingMd, false))
        } finally {
          isApplyingSetMarkdown = false
        }
      }
      if (isReady) {
        apply()
      } else if (!pendingApplyQueued) {
        pendingApplyQueued = true
        ready.then(apply)
      }
    },
    setAssetBaseUrl(url) {
      baseHolder.url = url || ''
    },
    undo() {
      if (!isReady) return false
      return crepe.editor.action((ctx) => {
        const view = ctx.get(editorViewCtx)
        const ok = pmUndo(view.state, view.dispatch)
        view.focus()
        return ok
      })
    },
    redo() {
      if (!isReady) return false
      return crepe.editor.action((ctx) => {
        const view = ctx.get(editorViewCtx)
        const ok = pmRedo(view.state, view.dispatch)
        view.focus()
        return ok
      })
    },
    selectAll() {
      if (!isReady) return false
      return crepe.editor.action((ctx) => {
        const view = ctx.get(editorViewCtx)
        view.dispatch(view.state.tr.setSelection(new AllSelection(view.state.doc)))
        view.focus()
        return true
      })
    },
    focus() {
      if (!isReady) return
      crepe.editor.action((ctx) => {
        const view = ctx.get(editorViewCtx)
        if (view && view.dom && document.activeElement !== view.dom) {
          try {
            view.dom.focus({ preventScroll: true })
          } catch (_) {
            view.dom.focus()
          }
        }
        if (view && !view.hasFocus()) {
          view.focus()
        }
      })
    },
    deleteBlock(domEl) {
      if (!isReady || !domEl) return false
      return crepe.editor.action((ctx) => {
        const view = ctx.get(editorViewCtx)
        const BLOCK_NAMES = {
          code_block: true,
          fence: true,
          table: true,
          blockquote: true,
          hr: true,
          thematic_break: true,
          'image-block': true,
          image: true,
          math_inline: true,
          math_block: true,
        }
        let foundFrom = -1
        let foundTo = -1
        view.state.doc.descendants((node, pos) => {
          if (foundFrom >= 0) return false
          if (BLOCK_NAMES[node.type.name]) {
            const nd = view.nodeDOM(pos)
            if (
              nd &&
              (nd === domEl ||
                (nd.contains && nd.contains(domEl)) ||
                (domEl.contains && domEl.contains(nd)))
            ) {
              foundFrom = pos
              foundTo = pos + node.nodeSize
              return false
            }
          }
          return true
        })
        if (foundFrom < 0) {
          try {
            const raw = view.posAtDOM(domEl, 0)
            const $pos = view.state.doc.resolve(
              Math.max(0, Math.min(view.state.doc.content.size, raw)),
            )
            for (let d = $pos.depth; d >= 1; d--) {
              const n = $pos.node(d)
              if (BLOCK_NAMES[n.type.name]) {
                foundFrom = $pos.before(d)
                foundTo = $pos.after(d)
                break
              }
            }
          } catch (_) {}
        }
        if (foundFrom < 0 || foundTo <= foundFrom) return false
        view.dispatch(
          view.state.tr.delete(foundFrom, foundTo).scrollIntoView(),
        )
        view.focus()
        return true
      })
    },
    placeCaretAfterImage(el, before) {
      if (!isReady) return false
      return crepe.editor.action((ctx) => {
        const view = ctx.get(editorViewCtx)
        const pos = imagePosOf(ctx, view, el)
        if (pos < 0) return false
        const node = view.state.doc.nodeAt(pos)
        if (!node) return false
        const target = before
          ? pos
          : Math.min(view.state.doc.content.size, pos + node.nodeSize)
        const $target = view.state.doc.resolve(target)
        const sel =
          TextSelection.near($target, before ? -1 : 1) ||
          TextSelection.near($target, before ? 1 : -1)
        if (sel) {
          view.dispatch(view.state.tr.setSelection(sel))
        }
        view.focus()
        return true
      })
    },
    insertImage(url, alt) {
      if (!isReady) return false
      crepe.editor.action((ctx) => {
        insertInlineImageNode(ctx, url, alt)
      })
      return true
    },
    insertTable(rows, cols) {
      if (!isReady) return false
      return crepe.editor.action((ctx) => {
        insertCustomTable(ctx, rows, cols)
        return true
      })
    },
    getTableState() {
      if (!isReady) return null
      return crepe.editor.action((ctx) => {
        const view = ctx.get(editorViewCtx)
        return getTableCursorInfo(view)
      })
    },
    tableAction(action) {
      if (!isReady) return false
      return crepe.editor.action((ctx) => runTableAction(ctx, action))
    },
    setTableAlign(align) {
      if (!isReady) return false
      const val = align === 'center' || align === 'right' ? align : 'left'
      return crepe.editor.action((ctx) => {
        const view = ctx.get(editorViewCtx)
        const info = getTableCursorInfo(view)
        if (!info) return false
        const commands = ctx.get(commandsCtx)
        let ok = false
        try {
          ok = !!commands.call(setAlignCommand.key, val)
        } catch (_) {
          ok = false
        }
        if (!ok) {
          const table = findTable(view.state.selection.$from)
          if (table) {
            const map = TableMap.get(table.node)
            let tr = view.state.tr
            const visited = new Set()
            for (let r = 0; r < map.height; r++) {
              const relPos = map.map[r * map.width + info.colIndex]
              if (visited.has(relPos)) continue
              visited.add(relPos)
              const cell = table.node.nodeAt(relPos)
              if (cell) {
                tr = tr.setNodeMarkup(table.start + relPos, null, {
                  ...cell.attrs,
                  alignment: val,
                })
              }
            }
            view.dispatch(tr)
            ok = true
          }
        }
        view.focus()
        return ok
      })
    },
    getTableAlign() {
      if (!isReady) return null
      return crepe.editor.action((ctx) => {
        const view = ctx.get(editorViewCtx)
        const $from = view.state.selection.$from
        for (let d = $from.depth; d > 0; d--) {
          const n = $from.node(d)
          if (n.type.name === 'table_cell' || n.type.name === 'table_header') {
            return n.attrs && n.attrs.alignment ? String(n.attrs.alignment) : 'left'
          }
        }
        return null
      })
    },
    // 原地切换指定块级 DOM 元素（p / h1~h6）的标题级别，不触发滚动跳动
    setBlockHeading(domEl, level) {
      if (!isReady || !domEl) return false
      return crepe.editor.action((ctx) => {
        const view = ctx.get(editorViewCtx)
        if (!view || !view.dom.contains(domEl)) return false
        const scroller = document.getElementById('editor')
        const prevScroll = scroller ? scroller.scrollTop : 0
        let pos = -1
        try {
          const raw = view.posAtDOM(domEl, 0)
          const $p = view.state.doc.resolve(Math.max(0, Math.min(raw, view.state.doc.content.size)))
          for (let d = $p.depth; d >= 1; d--) {
            const name = $p.node(d).type.name
            if (name === 'paragraph' || name === 'heading') {
              // 列表项内的段落不允许转为标题
              if (d > 1 && $p.node(d - 1).type.name === 'list_item') {
                return false
              }
              pos = $p.before(d)
              break
            }
          }
        } catch (_) {
          return false
        }
        if (pos < 0) return false
        const targetNode = view.state.doc.nodeAt(pos)
        if (!targetNode) return false
        const nextType =
          level === null || level === undefined
            ? paragraphSchema.type(ctx)
            : headingSchema.type(ctx)
        const nextAttrs =
          level === null || level === undefined ? null : { level: Number(level) }
        const tr = view.state.tr.setNodeMarkup(pos, nextType, nextAttrs)
        view.dispatch(tr)
        if (scroller) {
          scroller.scrollTop = prevScroll
          requestAnimationFrame(() => {
            scroller.scrollTop = prevScroll
          })
        }
        view.focus()
        return true
      })
    },
    // Image chrome (the floating widget in the shell page) works from the DOM
    // node, because Crepe's node view gives no handle to the ProseMirror
    // position. posAtDOM resolves it, then a plain transaction edits the node.
    deleteImage(el) {
      if (!isReady) return false
      return crepe.editor.action((ctx) => {
        const view = ctx.get(editorViewCtx)
        const pos = imagePosOf(ctx, view, el)
        if (pos < 0) return false
        const node = view.state.doc.nodeAt(pos)
        if (!node) return false
        view.dispatch(view.state.tr.delete(pos, pos + node.nodeSize))
        view.focus()
        return true
      })
    },
    setImageRatio(el, ratio) {
      if (!isReady) return false
      return crepe.editor.action((ctx) => {
        const view = ctx.get(editorViewCtx)
        const pos = imagePosOf(ctx, view, el)
        if (pos < 0) return false
        const node = view.state.doc.nodeAt(pos)
        if (!node || node.type !== imageBlockSchema.type(ctx)) return false
        const n = Math.max(0.05, Math.min(4, Number(ratio) || 1))
        view.dispatch(
          view.state.tr.setNodeAttribute(pos, 'ratio', Number(n.toFixed(3))),
        )
        return true
      })
    },
    insertHardBreak() {
      if (!isReady) return false
      crepe.editor.action((ctx) => {
        const view = ctx.get(editorViewCtx)
        const type = view.state.schema.nodes.hardbreak
        if (!type) return
        view.dispatch(view.state.tr.replaceSelectionWith(type.create()))
      })
      return true
    },
    insertText(text) {
      if (!isReady) return false
      crepe.editor.action((ctx) => {
        const view = ctx.get(editorViewCtx)
        view.dispatch(view.state.tr.insertText(text || ''))
        view.focus()
      })
      return true
    },
    destroy: () => crepe.destroy(),
  }
}

export const __getMarkdown = getMarkdown
export { Crepe, listenerCtx }

// esbuild's iife format drops ESM exports on the floor; the shell page loads
// this as a plain <script> and reads the factory off `window`.
window.__desknoteEditor = {
  createDeskNoteEditor,
  Crepe,
  listenerCtx,
  getMarkdown,
}
