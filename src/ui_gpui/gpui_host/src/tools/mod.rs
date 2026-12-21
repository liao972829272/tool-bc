mod engine;
pub(crate) mod paper;
use crate::{
    theme_bridge::{apply_gpui_theme, GpuiPalette},
    views::search_view::eval_quick_calculator,
    window_shell::{build_app_window_options, reveal_and_focus_own_window, set_own_window_topmost},
    OpenWindows,
};
use engine::{MODES, TOOLS};
use gpui_kit::component::{
    h_flex,
    input::{InputEvent, Textarea, TextareaState},
    scroll::ScrollableElement as _,
    v_flex, TitleBar,
};
use gpui_kit::{
    div, px, App, AppContext as _, ClipboardItem, Context, Entity, ExternalPaths,
    InteractiveElement as _, IntoElement, ParentElement as _, Render,
    StatefulInteractiveElement as _, Styled as _, Window,
};
use serde::{Deserialize, Serialize};
use std::{
    cell::RefCell,
    path::{Path, PathBuf},
    rc::Rc,
};

const TITLE: &str = "Tools3000 · 工作台";
#[derive(Default, Serialize, Deserialize)]
#[serde(default)]
struct Book {
    sheets: Vec<String>,
    sheet: usize,
    history: Vec<String>,
    names: Vec<String>,
    order: Vec<usize>,
    hidden: Vec<usize>,
    tint: usize,
    record: bool,
    recent: Vec<(usize, usize, String)>,
}
impl Book {
    fn normalize(&mut self) {
        if self.sheets.is_empty() {
            self.sheets.push(String::new())
        }
        self.sheet = self.sheet.min(self.sheets.len() - 1);
        self.names.resize(self.sheets.len(), String::new());
        let mut order = vec![];
        for i in self.order.iter().copied().chain(0..TOOLS.len()) {
            if i < TOOLS.len() && !order.contains(&i) {
                order.push(i)
            }
        }
        self.order = order;
        self.hidden.retain(|&i| i < TOOLS.len());
        self.hidden.sort_unstable();
        self.hidden.dedup();
        if self.hidden.len() == TOOLS.len() {
            self.hidden.clear()
        }
        self.tint %= 5;
        self.recent
            .retain(|(t, m, _)| *t < TOOLS.len() && *m < MODES[*t].len());
    }
    fn visible(&self) -> impl Iterator<Item = usize> + '_ {
        self.order
            .iter()
            .copied()
            .filter(|i| !self.hidden.contains(i))
    }
    fn save(&self, path: &Path) -> std::io::Result<()> {
        let dir = path.parent().unwrap();
        std::fs::create_dir_all(dir)?;
        let mut tmp = tempfile::NamedTempFile::new_in(dir)?;
        serde_json::to_writer(tmp.as_file_mut(), self)?;
        tmp.as_file().sync_all()?;
        tmp.persist(path).map_err(|e| e.error)?;
        Ok(())
    }
    fn import(&mut self, raw: &str) -> Result<(), String> {
        // Read the original calculator's exported JSON as well as the native backup.
        let data: serde_json::Value = serde_json::from_str(raw).map_err(|e| e.to_string())?;
        let src = data
            .get("sheets")
            .and_then(|s| s.as_array())
            .ok_or("缺少稿纸列表")?;
        if src.is_empty() || src.len() > 50 {
            return Err("稿纸数量无效".into());
        }
        let mut incoming = Book::default();
        for sheet in src {
            if sheet.is_string() {
                incoming = serde_json::from_value(data.clone()).map_err(|e| e.to_string())?;
                break;
            }
            let lines = sheet["lines"].as_array().ok_or("稿纸内容无效")?;
            if lines.len() > 2000 {
                return Err("超过 2000 行".into());
            }
            let mut text = vec![];
            for l in lines {
                let s = l["input"].as_str().ok_or("稿纸行无效")?;
                let note = l["note"].as_str().unwrap_or("");
                text.push(if note.is_empty() {
                    s.to_string()
                } else {
                    format!("{s} # {note}")
                });
            }
            incoming.sheets.push(text.join("\n"));
            incoming
                .names
                .push(sheet["name"].as_str().unwrap_or("").to_string());
        }
        incoming.normalize();
        let empty = self.sheets.len() == 1 && self.sheets[0].is_empty();
        if !empty && self.sheets.len() + incoming.sheets.len() > 50 {
            return Err("导入后超过 50 张稿纸".into());
        }
        if empty {
            self.sheets.clear();
            self.names.clear()
        }
        self.sheet = self.sheets.len() + incoming.sheet;
        self.sheets.extend(incoming.sheets);
        self.names.extend(incoming.names);
        self.history.extend(incoming.history);
        self.history.truncate(300);
        if data.get("order").is_some() {
            self.order = incoming.order;
            self.hidden = incoming.hidden;
            self.tint = incoming.tint;
        }
        Ok(())
    }
    fn remember(&mut self, raw: &str) {
        for line in raw.lines().filter(|s| result(s).is_some()) {
            self.history.retain(|x| x != line);
            self.history.insert(0, line.to_string());
            self.history.truncate(300);
        }
    }
}
fn store_path() -> PathBuf {
    if let Ok(exe) = std::env::current_exe() {
        if let Some(dir) = exe
            .parent()
            .filter(|p| p.join("portable.flag").is_file() || p.join("data").is_dir())
        {
            return dir.join("data").join("workbench.json");
        }
    }
    PathBuf::from(std::env::var_os("LOCALAPPDATA").unwrap_or_default())
        .join("Tools3000")
        .join("workbench.json")
}
fn calculation(line: &str) -> Option<crate::views::search_view::CalcResult> {
    let s = line.split('#').next()?.trim().trim_matches('=').trim();
    if s.is_empty() || s.len() > 158 {
        return None;
    }
    // The notebook accepts lone numbers and date-like subtractions. Preserve hex prefixes.
    let mut expr = String::from("=");
    for (i, ch) in s.char_indices() {
        if matches!(ch, 'x' | 'X') {
            let left = s[..i].trim_end();
            let right = s[i + 1..].trim_start();
            let last = left
                .rsplit(|c: char| !c.is_ascii_digit())
                .next()
                .unwrap_or("");
            if !(last == "0" && s[..i].ends_with('0'))
                && (!last.is_empty() || left.ends_with(')'))
                && right.starts_with(|c: char| c.is_ascii_digit() || c == '(' || c == '.')
            {
                expr.push('*');
                continue;
            }
        }
        expr.push(ch);
    }
    eval_quick_calculator(&expr)
}
fn result(line: &str) -> Option<String> {
    calculation(line).map(|r| r.display_value)
}
fn calculate(s: &str) -> String {
    s.lines()
        .enumerate()
        .filter_map(|(i, line)| {
            result(line).map(|v| {
                format!(
                    "{}    {}  =  {}",
                    i + 1,
                    line.split('#').next().unwrap().trim().trim_end_matches('='),
                    v
                )
            })
        })
        .collect::<Vec<_>>()
        .join("\n")
}
pub(crate) fn show_from_tray(title: &str, scratch: bool) {
    crate::window_shell::hide_own_window_by_title(title);
    crate::host_router::push_host_command(crate::host_router::HostUiCommand::ShowTools {
        scratch,
        initial: None,
    });
}

pub(super) fn open(
    wins: Rc<RefCell<OpenWindows>>,
    scratch: bool,
    initial: Option<String>,
    dark: bool,
    accent: String,
    cx: &mut App,
) {
    if scratch {
        return paper::open(wins, initial, dark, accent, cx);
    }
    let existing = wins.borrow().tools.clone();
    if let Some((handle, view)) = existing {
        if handle
            .update(cx, |_, window, cx| {
                view.update(cx, |v, cx| v.switch(scratch, initial.clone(), window, cx));
                window.activate_window();
            })
            .is_ok()
        {
            reveal_and_focus_own_window(TITLE);
            return;
        }
        wins.borrow_mut().tools = None;
    }
    if wins.borrow().opening_tools {
        return;
    }
    wins.borrow_mut().opening_tools = true;
    let opts = build_app_window_options(TITLE, 940., 640., 690., 450., cx);
    let task = gpui_kit::open_window(opts, cx, move |window, cx| {
        apply_gpui_theme(dark, &accent, Some(window), cx);
        cx.new(|cx| ToolView::new(scratch, initial, dark, accent, window, cx))
    });
    cx.spawn(async move |_| {
        let res = task.await;
        let mut guard = wins.borrow_mut();
        guard.opening_tools = false;
        if let Ok(pair) = res {
            guard.tools = Some(pair);
            drop(guard);
            reveal_and_focus_own_window(TITLE);
        }
    })
    .detach();
}
pub(super) struct ToolView {
    pub dark: bool,
    pub accent: String,
    input: Entity<TextareaState>,
    book: Book,
    path: PathBuf,
    storage_error: bool,
    scratch: bool,
    tool: usize,
    mode: usize,
    draft: String,
    output: String,
    menu: bool,
    history: bool,
    pinned: bool,
    confirm: bool,
    confirm_history: bool,
    message: String,
    keypad: bool,
}
impl ToolView {
    fn new(
        scratch: bool,
        initial: Option<String>,
        dark: bool,
        accent: String,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) -> Self {
        let path = store_path();
        let mut storage_error = false;
        let mut book = match std::fs::read(&path) {
            Ok(raw) => serde_json::from_slice(&raw).unwrap_or_else(|_| {
                storage_error = true;
                Book::default()
            }),
            Err(e) => {
                storage_error = e.kind() != std::io::ErrorKind::NotFound;
                Book::default()
            }
        };
        book.normalize();
        let tool = book.visible().next().unwrap_or(0);
        let input = cx.new(|cx| {
            TextareaState::new(window, cx)
                .soft_wrap(true)
                .auto_grow(8, 24)
        });
        cx.subscribe_in(&input, window, |this, state, ev: &InputEvent, _, cx| {
            if matches!(ev, InputEvent::Change) {
                let value = state.read(cx).value().to_string();
                if this.scratch {
                    if this.book.sheets[this.book.sheet] != value {
                        this.book.sheets[this.book.sheet] = value;
                        this.save();
                    }
                } else if this.draft != value {
                    this.draft = value;
                    this.output.clear();
                }
                this.confirm = false;
                this.message.clear();
                cx.notify();
            }
        })
        .detach();
        let mut view = Self {
            message: String::new(),
            keypad: false,
            dark,
            accent,
            book,
            path,
            storage_error,
            input,
            tool,
            mode: 0,
            scratch,
            draft: String::new(),
            output: String::new(),
            menu: false,
            history: false,
            pinned: false,
            confirm: false,
            confirm_history: false,
        };
        view.switch(scratch, initial, window, cx);
        view
    }
    fn save(&mut self) {
        if !self.storage_error && self.book.save(&self.path).is_err() {
            self.storage_error = true
        }
    }
    fn switch(
        &mut self,
        scratch: bool,
        initial: Option<String>,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        self.message.clear();
        self.scratch = scratch;
        self.menu = false;
        self.history = false;
        self.confirm = false;
        self.confirm_history = false;
        if let Some(text) = initial {
            if scratch {
                if self.book.sheets.len() < 50 {
                    if self.book.sheets.len() == 1
                        && self.book.sheets[0].is_empty()
                        && !text.is_empty()
                    {
                        self.book.names.clear();
                        self.book.sheets.clear();
                    }
                    self.book.sheet = self.book.sheets.len();
                    self.book.sheets.push(text);
                    self.book.names.push(String::new());
                    self.save();
                } else {
                    self.message = "已达 50 页上限，请先导出并整理稿纸".into();
                }
            } else {
                self.tool = engine::detect(&text);
                self.mode = usize::from(
                    matches!(self.tool, 4 | 6) && (text.contains('%') || self.tool == 6),
                );
                self.draft = text;
                self.output.clear();
            }
        }
        let raw = if scratch {
            &self.book.sheets[self.book.sheet]
        } else {
            &self.draft
        };
        self.input.update(cx, |s, cx| {
            s.set_value(raw.clone(), window, cx);
            s.focus(window, cx);
        });
        cx.notify();
    }
    fn run(&mut self) {
        self.message.clear();
        if self.scratch {
            self.book
                .remember(&self.book.sheets[self.book.sheet].clone());
            self.save();
        } else {
            match engine::convert(self.tool, self.mode, &self.draft) {
                Ok(value) => {
                    self.output = value;
                    if self.book.record && !self.draft.is_empty() && self.draft.len() <= 8192 {
                        let row = (self.tool, self.mode, self.draft.clone());
                        self.book.recent.retain(|v| v != &row);
                        self.book.recent.insert(0, row);
                        self.book.recent.truncate(100);
                        self.save();
                    }
                }
                Err(e) => self.output = format!("⚠  {e}"),
            }
        }
    }
    fn import(&mut self, files: &[PathBuf], window: &mut Window, cx: &mut Context<Self>) {
        if self.scratch || files.is_empty() {
            return;
        }
        let tool = self.tool;
        let mut lines = vec![];
        let total = files.iter().try_fold(0u64, |sum, path| {
            sum.checked_add(path.metadata().ok()?.len())
        });
        if files.len() > 32 || total.is_none_or(|n| n > 32 << 20) {
            self.output = "一次最多 32 个文件，总计不超过 32 MiB".into();
            cx.notify();
            return;
        }
        for path in files {
            match engine::read_file(path, tool) {
                Ok(text) if matches!(tool, 0 | 3 | 8) => {
                    if files.len() > 1 {
                        lines.push(
                            path.file_name()
                                .unwrap_or_default()
                                .to_string_lossy()
                                .to_string(),
                        )
                    }
                    lines.push(text)
                }
                Ok(text) => {
                    self.draft = text;
                    self.switch(false, None, window, cx);
                    self.run();
                    return;
                }
                Err(e) => lines.push(format!("⚠  {e}")),
            }
        }
        self.output = lines.join("\n");
        cx.notify();
    }
    fn button(
        &self,
        id: String,
        label: String,
        active: bool,
        p: GpuiPalette,
        cx: &mut Context<Self>,
        action: impl Fn(&mut Self, &mut Window, &mut Context<Self>) + 'static,
    ) -> impl IntoElement {
        div()
            .id(gpui_kit::SharedString::from(id))
            .rounded(px(6.))
            .px(px(9.))
            .py(px(6.))
            .text_size(px(13.))
            .cursor_pointer()
            .bg(if active { p.accent } else { p.surface_elevated })
            .text_color(if active { p.on_accent } else { p.text_primary })
            .hover(move |s| {
                s.bg(if active {
                    p.accent_hover
                } else {
                    p.surface_hover
                })
            })
            .child(label)
            .on_click(cx.listener(move |v, _, w, c| {
                action(v, w, c);
                c.notify()
            }))
    }
}
impl Render for ToolView {
    fn render(&mut self, _window: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        let colors = ["", "amber", "blue", "mint", "violet"];
        let p = GpuiPalette::from_tokens(
            self.dark,
            if self.book.tint == 0 {
                &self.accent
            } else {
                colors[self.book.tint]
            },
        );
        let scratch = self.scratch;
        let current = self.book.sheet;
        let tool = self.tool;
        macro_rules! btn {
            ($id:expr,$label:expr,$on:expr,$cb:expr) => {
                self.button(($id).to_string(), ($label).to_string(), $on, p, cx, $cb)
            };
        }
        let bar = h_flex()
            .gap(px(8.))
            .flex_wrap()
            .child(btn!("paper", "计算稿纸", false, |_, _, _| {
                crate::host_router::push_host_command(
                    crate::host_router::HostUiCommand::ShowTools {
                        scratch: true,
                        initial: None,
                    },
                )
            }))
            .child(btn!("codec", "小工具", !scratch, |v, w, c| v
                .switch(false, None, w, c)))
            .child(btn!("history", "历史", self.history, |v, _, _| {
                v.history = !v.history;
                v.confirm = false;
                v.confirm_history = false;
                v.menu = false
            }))
            .child(btn!("pin", "置顶", self.pinned, |v, _, _| {
                if set_own_window_topmost(TITLE, !v.pinned) {
                    v.pinned = !v.pinned
                }
            }))
            .child(btn!("tint", "换色", false, |v, _, _| {
                v.book.tint = (v.book.tint + 1) % 5;
                v.save()
            }));
        let mut side = v_flex()
            .w(px(180.))
            .flex_shrink_0()
            .gap(px(6.))
            .p(px(10.))
            .bg(p.sidebar_bg)
            .id("workbench-side")
            .overflow_y_scrollbar();
        if self.history {
            side = side.child(btn!(
                "forget",
                if self.confirm_history {
                    "确认清空"
                } else {
                    "清空历史"
                },
                false,
                |v, _, _| {
                    if v.confirm_history {
                        if v.scratch {
                            v.book.history.clear()
                        } else {
                            v.book.recent.clear()
                        }
                        v.confirm_history = false;
                        v.save()
                    } else {
                        v.confirm_history = true
                    }
                }
            ));
            if scratch {
                for (i, s) in self.book.history.iter().enumerate() {
                    side = side.child(btn!(
                        format!("history-{i}"),
                        s.chars().take(36).collect::<String>(),
                        false,
                        move |v, w, c| {
                            let line = v.book.history[i].clone();
                            let raw = &mut v.book.sheets[v.book.sheet];
                            if !raw.is_empty() {
                                raw.push('\n')
                            }
                            raw.push_str(&line);
                            v.switch(true, None, w, c);
                            v.save();
                        }
                    ));
                }
            } else {
                for (i, (_, _, s)) in self.book.recent.iter().enumerate() {
                    side = side.child(btn!(
                        format!("recent-{i}"),
                        s.chars().take(28).collect::<String>(),
                        false,
                        move |v, w, c| {
                            (v.tool, v.mode, v.draft) = v.book.recent[i].clone();
                            v.switch(false, None, w, c);
                            v.run();
                        }
                    ));
                }
            }
        } else if scratch {
            side = side.child(btn!("add", "+ 新建稿纸", false, |v, w, c| v.switch(
                true,
                Some(String::new()),
                w,
                c
            )));
            for (i, s) in self.book.sheets.iter().enumerate() {
                let title = &self.book.names[i];
                let name = if title.is_empty() {
                    s.lines().next().unwrap_or("")
                } else {
                    title
                }
                .chars()
                .take(12)
                .collect::<String>();
                side = side.child(btn!(
                    format!("sheet-{i}"),
                    format!("{:02}  {name}", i + 1),
                    current == i,
                    move |v, w, c| {
                        v.book.sheet = i;
                        v.switch(true, None, w, c);
                        v.save();
                    }
                ));
            }
        } else {
            side = side.child(btn!(
                "menu",
                if self.menu {
                    "完成排序"
                } else {
                    "管理菜单"
                },
                self.menu,
                |v, _, _| v.menu = !v.menu
            ));
            for (index, &t) in self.book.order.iter().enumerate() {
                let hidden = self.book.hidden.contains(&t);
                if self.menu {
                    side = side.child(
                        h_flex()
                            .gap(px(4.))
                            .child(btn!(format!("up-{t}"), "↑", false, move |v, _, _| {
                                v.book.order.swap(index, index.saturating_sub(1));
                                v.save()
                            }))
                            .child(btn!(format!("down-{t}"), "↓", false, move |v, _, _| {
                                v.book.order.swap(index, (index + 1).min(TOOLS.len() - 1));
                                v.save()
                            }))
                            .child(btn!(
                                format!("visible-{t}"),
                                format!("{} {}", if hidden { "○" } else { "✓" }, TOOLS[t]),
                                !hidden,
                                move |v, _, _| {
                                    if hidden {
                                        v.book.hidden.retain(|&n| n != t)
                                    } else if v.book.visible().count() > 1 {
                                        v.book.hidden.push(t)
                                    }
                                    if v.book.hidden.contains(&v.tool) {
                                        let next = v.book.visible().next().unwrap_or(0);
                                        v.tool = next;
                                        v.mode = 0;
                                        v.output.clear();
                                    }
                                    v.save();
                                }
                            )),
                    );
                } else if !hidden {
                    side = side.child(btn!(
                        format!("tool-{t}"),
                        TOOLS[t],
                        tool == t,
                        move |v, _, _| {
                            v.tool = t;
                            v.mode = 0;
                            v.output.clear();
                        }
                    ));
                }
            }
            if self.menu {
                side = side.child(btn!(
                    "reset-menu",
                    "恢复默认菜单",
                    false,
                    |v, _, _| {
                        v.book.order = (0..TOOLS.len()).collect();
                        v.book.hidden.clear();
                        v.save()
                    }
                ));
            }
            side = side.child(btn!(
                "record",
                "记录输入历史",
                self.book.record,
                |v, _, _| {
                    v.book.record = !v.book.record;
                    v.save()
                }
            ));
        }
        let mut modes = h_flex().gap(px(5.)).flex_wrap();
        if scratch {
            modes = modes
                .child(
                    div()
                        .text_color(p.text_muted)
                        .child("每行一个算式，# 后可写备注。也可直接记笔记。"),
                )
                .child(btn!(
                    "delete",
                    if self.confirm {
                        "确认删除"
                    } else {
                        "删除本页"
                    },
                    false,
                    |v, w, c| {
                        if !v.confirm {
                            v.confirm = true;
                            return;
                        }
                        v.book.names.remove(v.book.sheet);
                        v.book.sheets.remove(v.book.sheet);
                        v.book.normalize();
                        v.switch(true, None, w, c);
                        v.save();
                    }
                ));
        } else {
            for (i, label) in MODES[tool].iter().enumerate() {
                modes = modes.child(btn!(
                    format!("mode-{i}"),
                    label,
                    self.mode == i,
                    move |v, _, _| {
                        v.mode = i;
                        v.run()
                    }
                ));
            }
        }
        let output = if scratch {
            calculate(&self.book.sheets[current])
        } else {
            self.output.clone()
        };
        let mut actions = h_flex()
            .gap(px(7.))
            .flex_wrap()
            .child(btn!(
                "run",
                if scratch {
                    "记入历史"
                } else if tool == 2 && self.draft.is_empty() {
                    "生成 UUID"
                } else {
                    "转换"
                },
                true,
                |v, _, _| v.run()
            ))
            .child(btn!("copy", "复制结果", false, |v, _, c| {
                let text = if v.scratch {
                    calculate(&v.book.sheets[v.book.sheet])
                } else {
                    v.output.clone()
                };
                if !text.is_empty() {
                    c.write_to_clipboard(ClipboardItem::new_string(text));
                    v.message = "已复制完整结果".into()
                }
            }));
        if scratch {
            actions = actions
                .child(btn!("carry", "承接结果", false, |v, w, c| {
                    let sheet = &mut v.book.sheets[v.book.sheet];
                    let line = sheet.trim_end().lines().last().unwrap_or("");
                    if let Some(value) = result(line) {
                        let next = value.replace(',', "");
                        sheet.push('\n');
                        sheet.push_str(&next);
                        v.save();
                        v.switch(true, None, w, c);
                    }
                }))
                .child(btn!("keys", "键盘", self.keypad, |v, _, _| v.keypad =
                    !v.keypad))
                .child(btn!("backup", "导出稿纸", false, |v, _, _| {
                    if let Some(path) = rfd::FileDialog::new()
                        .set_file_name("notebook.json")
                        .save_file()
                    {
                        let mut snapshot = serde_json::to_value(&v.book).unwrap_or_default();
                        if let Some(map) = snapshot.as_object_mut() {
                            map.remove("recent");
                        }
                        v.message = match std::fs::write(path, snapshot.to_string()) {
                            Ok(_) => "已导出稿纸、计算历史和菜单偏好".into(),
                            Err(e) => e.to_string(),
                        };
                    }
                }))
                .child(btn!("restore", "导入稿纸", false, |v, w, c| {
                    if let Some(path) = rfd::FileDialog::new()
                        .add_filter("JSON", &["json"])
                        .pick_file()
                    {
                        if path.metadata().map_or(true, |m| m.len() > 16 << 20) {
                            v.message = "请选择小于 16 MiB 的文件".into();
                            return;
                        }
                        match std::fs::read_to_string(path)
                            .map_err(|e| e.to_string())
                            .and_then(|s| v.book.import(&s))
                        {
                            Ok(_) => {
                                v.save();
                                v.switch(true, None, w, c);
                                v.message = "已导入".into()
                            }
                            Err(e) => v.message = e,
                        }
                    }
                }));
            if self.keypad {
                for key in [
                    "7", "8", "9", "/", "4", "5", "6", "*", "1", "2", "3", "-", "0", ".", "%", "+",
                    "(", ")", "⌫", "↵",
                ] {
                    actions =
                        actions.child(btn!(format!("key-{key}"), key, false, move |v, w, c| {
                            let s = &mut v.book.sheets[v.book.sheet];
                            match key {
                                "⌫" => {
                                    s.pop();
                                }
                                "↵" => s.push('\n'),
                                _ => s.push_str(key),
                            }
                            v.save();
                            v.switch(true, None, w, c);
                        }));
                }
            }
        } else {
            actions = actions
                .child(btn!("detect", "自动识别", false, |v, w, c| {
                    let input = v.draft.clone();
                    v.switch(false, Some(input), w, c);
                    v.run();
                }))
                .child(btn!("file", "打开文件", false, |v, w, c| {
                    if let Some(files) = rfd::FileDialog::new().pick_files() {
                        v.import(&files, w, c)
                    }
                }))
                .child(btn!("clear", "清空", false, |v, w, c| {
                    v.draft.clear();
                    v.output.clear();
                    v.switch(false, None, w, c)
                }))
                .child(btn!("save", "保存结果", false, |v, _, _| {
                    if let Some(path) = rfd::FileDialog::new()
                        .set_file_name("result.txt")
                        .save_file()
                    {
                        if let Err(e) = std::fs::write(path, &v.output) {
                            v.output = e.to_string()
                        }
                    }
                }));
        }
        let hint = if self.storage_error {
            "无法安全保存，原数据已保留，请复制当前内容备份"
        } else if output.chars().nth(6000).is_some() {
            "仅预览前 6000 个字符，复制和保存包含完整结果"
        } else if scratch {
            "自动保存  ·  Alt+C"
        } else if tool == 8 {
            "拖入二维码图片或输入图片 Base64，解码结果不会自动打开"
        } else {
            "支持拖入文件  ·  Ctrl+Alt+E"
        };
        let body = v_flex()
            .flex_1()
            .min_w_0()
            .p(px(14.))
            .gap(px(12.))
            .child(modes)
            .child(
                div()
                    .bg(p.input_bg)
                    .border_1()
                    .border_color(p.border_subtle)
                    .rounded(px(8.))
                    .p(px(10.))
                    .max_h(px(if self.keypad && scratch { 140. } else { 240. }))
                    .id("workbench-editor")
                    .overflow_y_scrollbar()
                    .child(Textarea::new(&self.input).appearance(false)),
            )
            .child(actions)
            .child(
                div()
                    .flex_1()
                    .min_h_0()
                    .bg(p.paper_bg)
                    .rounded(px(8.))
                    .p(px(12.))
                    .id("workbench-result")
                    .overflow_y_scrollbar()
                    .child(output.chars().take(6000).collect::<String>()),
            )
            .child(div().text_size(px(12.)).text_color(p.text_muted).child(
                if self.message.is_empty() || self.storage_error {
                    hint.to_string()
                } else {
                    self.message.clone()
                },
            ));
        v_flex()
            .size_full()
            .bg(p.window_bg)
            .text_color(p.text_primary)
            .text_size(px(14.))
            .on_drop(cx.listener(|v, paths: &ExternalPaths, w, c| v.import(paths.paths(), w, c)))
            .child(TitleBar::new().child(div().child(TITLE)))
            .child(div().px(px(12.)).py(px(8.)).child(bar))
            .child(
                h_flex()
                    .flex_1()
                    .min_h_0()
                    .items_stretch()
                    .child(side)
                    .child(body),
            )
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn sheets_and_menu_survive_reload() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("book.json");
        let mut b = Book::default();
        b.normalize();
        b.sheets[0] = "便签\n3*7 # 单价".into();
        b.order.swap(0, 8);
        b.hidden.push(2);
        b.remember("3*7 # 单价\n仅备注");
        b.save(&path).unwrap();
        let mut loaded: Book = serde_json::from_slice(&std::fs::read(path).unwrap()).unwrap();
        loaded.normalize();
        assert_eq!(loaded.history.len(), 1);
        assert!(calculate(&loaded.sheets[0]).contains("21"));
        assert_eq!(loaded.visible().next(), Some(8));
        assert_eq!(loaded.visible().count(), 8);
    }
    #[test]
    fn paper_expressions() {
        for (source, expected) in [
            ("10X12", "120"),
            ("0x10+1", "17"),
            ("99x878", "86922"),
            ("2026-12-03", "2011"),
            ("42", "42"),
            ("200 + 15%", "230"),
            ("2^3^2", "512"),
        ] {
            assert_eq!(
                result(source).unwrap().replace(',', ""),
                expected,
                "{source}"
            );
        }
        assert!(result("仅备注").is_none());
        assert!(result("10/0").is_none());
    }
    #[test]
    fn import_legacy() {
        let mut b = Book::default();
        b.normalize();
        b.import(r#"{"sheets":[{"name":"旧纸","lines":[{"input":"2*6","note":"价格"}]}]}"#)
            .unwrap();
        assert_eq!(b.sheets[0], "2*6 # 价格");
        assert_eq!(b.names[0], "旧纸");
        assert!(b.import(r#"{"sheets":[{}]}"#).is_err());
        assert_eq!(b.sheets.len(), 1);
    }
    #[test]
    fn repair_menu() {
        let mut b = Book {
            order: vec![2, 2, 888],
            hidden: (0..9).collect(),
            ..Default::default()
        };
        b.normalize();
        assert_eq!(b.visible().count(), 9);
    }
}
