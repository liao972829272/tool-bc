use super::*;
use crate::assets_icons::lucide_svg;
use chrono::{Local, TimeZone};
use gpui_kit::component::input::{Input, InputState};
use gpui_kit::{
    prelude::FluentBuilder as _, rgb, FontWeight, KeyDownEvent, MouseButton, ScrollHandle,
    Subscription,
};
mod snapshot;
const NAME: &str = "Tools3000 · 计算稿纸";
fn now() -> i64 {
    Local::now().timestamp_millis()
}
fn stamp(t: i64) -> String {
    Local
        .timestamp_millis_opt(t)
        .single()
        .unwrap_or_else(Local::now)
        .format("%Y/%m/%d %H:%M")
        .to_string()
}

#[derive(Default, Clone, Serialize, Deserialize)]
struct Line {
    input: String,
    #[serde(default)]
    note: String,
}
impl Line {
    fn parse(raw: &str) -> Self {
        let (input, note) = raw
            .split_once('#')
            .map(|(s, n)| (s.trim_end(), n.trim_start()))
            .unwrap_or((raw, ""));
        Self {
            input: input.into(),
            note: note.into(),
        }
    }
    fn empty(&self) -> bool {
        self.input.is_empty() && self.note.is_empty()
    }
}
#[derive(Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
struct Sheet {
    #[serde(default)]
    name: String,
    #[serde(default = "now")]
    created_at: i64,
    lines: Vec<Line>,
}
impl Sheet {
    fn new(raw: &str) -> Self {
        Self {
            name: String::new(),
            created_at: now(),
            lines: raw
                .split('\n')
                .map(|x| Line::parse(x.trim_end_matches('\r')))
                .collect(),
        }
    }
    fn label(&self) -> String {
        if self.name.is_empty() {
            stamp(self.created_at)
        } else {
            self.name.clone()
        }
    }
}
#[derive(Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
struct Entry {
    expression: String,
    display_value: String,
    copy_value: String,
    note: String,
    sheet_name: String,
    created_at: i64,
}
impl Entry {
    fn from_line(l: &Line, sheet_name: String) -> Option<Self> {
        let v = calculation(&l.input)?;
        Some(Self {
            expression: l.input.clone(),
            display_value: v.display_value,
            copy_value: v.copy_value,
            note: l.note.clone(),
            sheet_name,
            created_at: now(),
        })
    }
}
#[derive(Default, Serialize, Deserialize)]
struct Pages {
    sheets: Vec<Sheet>,
    #[serde(default)]
    sheet: usize,
    #[serde(default)]
    history: Vec<Entry>,
    #[serde(default)]
    tint: usize,
}
impl Pages {
    fn blank() -> Self {
        Self {
            sheets: vec![Sheet::new("")],
            ..Self::default()
        }
    }
    fn current(&self) -> &Sheet {
        &self.sheets[self.sheet]
    }
    fn page(&mut self) -> &mut Sheet {
        &mut self.sheets[self.sheet]
    }
    fn unused(&self) -> bool {
        self.sheets.len() == 1
            && self.current().name.is_empty()
            && self.current().lines.len() == 1
            && self.current().lines[0].empty()
    }
    fn decode(raw: &[u8]) -> Result<Self, String> {
        let v: serde_json::Value = serde_json::from_slice(raw).map_err(|e| e.to_string())?;
        let mut p: Self = if v["sheets"][0].is_string() {
            let b: Book = serde_json::from_value(v).map_err(|e| e.to_string())?;
            Self {
                sheet: b.sheet,
                tint: b.tint,
                sheets: b
                    .sheets
                    .iter()
                    .enumerate()
                    .map(|(i, s)| {
                        let mut a = Sheet::new(s);
                        a.name = b.names.get(i).cloned().unwrap_or_default();
                        a
                    })
                    .collect(),
                history: b
                    .history
                    .iter()
                    .filter_map(|s| Entry::from_line(&Line::parse(s), String::new()))
                    .collect(),
            }
        } else {
            let active = v["activeSheetId"].as_str().and_then(|id| {
                v["sheets"]
                    .as_array()?
                    .iter()
                    .position(|s| s["id"].as_str() == Some(id))
            });
            let mut p: Self = serde_json::from_value(v).map_err(|e| e.to_string())?;
            if let Some(i) = active {
                p.sheet = i
            }
            p
        };
        if p.sheets.is_empty()
            || p.sheets.len() > 50
            || p.sheets.iter().any(|s| s.lines.len() > 2000)
        {
            return Err("稿纸数量或行数无效".into());
        }
        for s in &mut p.sheets {
            if s.lines.is_empty() {
                s.lines.push(Line::default())
            }
        }
        p.sheet = p.sheet.min(p.sheets.len() - 1);
        p.history.truncate(300);
        p.tint %= 5;
        Ok(p)
    }
    fn load(path: &Path) -> Result<Self, String> {
        let mut source = path.to_owned();
        if !source.try_exists().map_err(|e| e.to_string())? {
            source = path.with_file_name("workbench.json");
        }
        match std::fs::read(source) {
            Ok(raw) => Self::decode(&raw),
            Err(e) if e.kind() == std::io::ErrorKind::NotFound => Ok(Self::blank()),
            Err(e) => Err(e.to_string()),
        }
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
    fn commit(&mut self, i: usize) -> String {
        let Some(entry) = Entry::from_line(&self.current().lines[i], self.current().label()) else {
            return String::new();
        };
        let raw = entry.copy_value.clone();
        self.history.retain(|h| {
            h.expression != entry.expression
                || h.note != entry.note
                || h.sheet_name != entry.sheet_name
        });
        self.history.insert(0, entry);
        self.history.truncate(300);
        raw
    }
    fn merge(&mut self, mut other: Self) -> Result<(), String> {
        if self.unused() {
            self.sheets.clear()
        }
        if self.sheets.len() + other.sheets.len() > 50 {
            return Err("最多 50 张稿纸".into());
        }
        self.sheet = self.sheets.len() + other.sheet;
        self.sheets.append(&mut other.sheets);
        self.history.append(&mut other.history);
        self.history.truncate(300);
        Ok(())
    }
}

pub(super) fn open(
    wins: Rc<RefCell<OpenWindows>>,
    initial: Option<String>,
    dark: bool,
    accent: String,
    cx: &mut App,
) {
    let existing = wins.borrow().paper.clone();
    if let Some((h, v)) = existing {
        if h.update(cx, |_, w, c| {
            w.activate_window();
            v.update(c, |p, c| {
                if let Some(s) = initial.clone() {
                    p.create(s, w, c)
                } else {
                    p.focus(p.row, w, c)
                }
            })
        })
        .is_ok()
        {
            reveal_and_focus_own_window(NAME);
            return;
        }
        wins.borrow_mut().paper = None;
    }
    if wins.borrow().opening_paper {
        return;
    }
    wins.borrow_mut().opening_paper = true;
    let opts = build_app_window_options(NAME, 800., 600., 500., 340., cx);
    let task = gpui_kit::open_window(opts, cx, move |w, c| {
        apply_gpui_theme(dark, &accent, Some(w), c);
        c.new(|c| Paper::new(initial, dark, w, c))
    });
    cx.spawn(async move |_| {
        let res = task.await;
        let mut g = wins.borrow_mut();
        g.opening_paper = false;
        if let Ok(pair) = res {
            g.paper = Some(pair);
            drop(g);
            reveal_and_focus_own_window(NAME);
        }
    })
    .detach();
}
#[derive(PartialEq, Clone, Copy)]
enum Panel {
    None,
    Menu,
    Pad,
    Palette,
    Rename,
    Clear,
    Delete,
    Erase,
}
pub(crate) struct Paper {
    pub dark: bool,
    pages: Pages,
    path: PathBuf,
    blocked: bool,
    row: usize,
    pinned: bool,
    history: bool,
    panel: Panel,
    inputs: Vec<Entity<TextareaState>>,
    subscriptions: Vec<Subscription>,
    _keys: Subscription,
    note: Option<Entity<InputState>>,
    name: Entity<InputState>,
    scroll: ScrollHandle,
    message: String,
}
impl Paper {
    fn new(initial: Option<String>, dark: bool, w: &mut Window, c: &mut Context<Self>) -> Self {
        let path = store_path().with_file_name("paper.json");
        let loaded = Pages::load(&path);
        let blocked = loaded.is_err();
        let name = c.new(|c| InputState::new(w, c).placeholder("稿纸名称"));
        // Bound input actions (notably Textarea's newline) run before
        // capture_key_down. Intercept only in this window and never consume IME composition.
        let window = w.window_handle();
        let weak = c.entity().downgrade();
        let keys = c.intercept_keystrokes(move |ev, w, c| {
            if w.window_handle() != window {
                return;
            }
            let key = ev.keystroke.key.as_str();
            if !matches!(key, "enter" | "escape" | "up" | "down" | "backspace")
                && !ev.keystroke.modifiers.control
                && !ev.keystroke.modifiers.alt
            {
                return;
            }
            let event = KeyDownEvent {
                keystroke: ev.keystroke.clone(),
                is_held: false,
                prefer_character_input: false,
            };
            let _ = weak.update(c, |p, c| p.key(&event, w, c));
        });
        let mut p = Self {
            _keys: keys,
            path,
            pages: loaded.unwrap_or_else(|_| Pages::blank()),
            blocked,
            dark,
            row: 0,
            pinned: false,
            history: false,
            panel: Panel::None,
            inputs: vec![],
            subscriptions: vec![],
            note: None,
            name,
            scroll: ScrollHandle::new(),
            message: String::new(),
        };
        c.observe_window_activation(w, |p, w, _| {
            if !w.is_window_active() && !p.pinned && !p.blocked {
                w.remove_window()
            }
        })
        .detach();
        p.reload(w, c);
        if let Some(text) = initial {
            p.create(text, w, c)
        }
        p.save();
        p
    }
    fn save(&mut self) {
        if !self.blocked && self.pages.save(&self.path).is_err() {
            self.blocked = true
        }
    }
    fn line(&self) -> &Line {
        &self.pages.current().lines[self.row]
    }
    fn reload(&mut self, w: &mut Window, c: &mut Context<Self>) {
        self.message.clear();
        self.inputs.clear();
        self.subscriptions.clear();
        self.panel = Panel::None;
        self.note = None;
        for l in &self.pages.current().lines {
            let e = c.new(|c| {
                TextareaState::new(w, c)
                    .auto_grow(1, 32)
                    .soft_wrap(true)
                    .placeholder("计算公式")
                    .default_value(l.input.clone())
            });
            self.subscriptions
                .push(c.subscribe_in(&e, w, |p, e, event: &InputEvent, w, c| {
                    let Some(i) = p.inputs.iter().position(|s| s == e) else {
                        return;
                    };
                    match event {
                        InputEvent::Focus => {
                            if p.row != i || p.note.is_some() {
                                p.note = None;
                                p.row = i;
                            }
                            c.notify()
                        }
                        InputEvent::Change => {
                            let raw = e.read(c).value().to_string();
                            let value = raw.replace(['\r', '\n'], " ");
                            if raw != value {
                                e.update(c, |s, c| {
                                    s.set_value(value.clone(), w, c);
                                    s.set_selected_range(value.len()..value.len(), c)
                                })
                            }
                            p.pages.page().lines[i].input = value;
                            p.message.clear();
                            p.save();
                            c.notify()
                        }
                        _ => {}
                    }
                }));
            self.inputs.push(e);
        }
        self.focus(self.inputs.len() - 1, w, c);
    }
    fn focus(&mut self, i: usize, w: &mut Window, c: &mut Context<Self>) {
        self.row = i;
        self.note = None;
        self.panel = Panel::None;
        self.inputs[i].update(c, |s, c| {
            let n = s.value().len();
            s.set_selected_range(n..n, c);
            s.focus(w, c)
        });
        self.scroll.scroll_to_item(i);
        c.notify()
    }
    fn create(&mut self, text: String, w: &mut Window, c: &mut Context<Self>) {
        let s = Sheet::new(&text);
        if s.lines.len() > 2000 || self.pages.sheets.len() >= 50 {
            self.message = "最多 50 张，每张 2000 行".into();
            return;
        }
        if !text.is_empty() && self.pages.unused() {
            self.pages.sheets.clear()
        }
        self.pages.sheet = self.pages.sheets.len();
        self.pages.sheets.push(s);
        self.history = false;
        self.reload(w, c);
        self.save()
    }
    fn add(&mut self, mode: Option<String>, w: &mut Window, c: &mut Context<Self>) {
        let i = self.row;
        if self.inputs.len() >= 2000 {
            self.message = "每张最多 2000 行".into();
            return;
        }
        let value = mode.unwrap_or_else(|| self.pages.commit(i));
        self.pages.page().lines.insert(
            i + 1,
            Line {
                input: value,
                ..Line::default()
            },
        );
        self.reload(w, c);
        self.focus(i + 1, w, c);
        self.save()
    }
    fn edit_note(&mut self, w: &mut Window, c: &mut Context<Self>) {
        if self.note.is_some() {
            self.focus(self.row, w, c);
            return;
        }
        let i = self.row;
        let e = c.new(|c| {
            InputState::new(w, c)
                .default_value(self.line().note.clone())
                .placeholder("备注说明")
        });
        c.subscribe_in(&e, w, move |p, e, event: &InputEvent, _, c| {
            if matches!(event, InputEvent::Change) && p.note.as_ref() == Some(e) {
                p.pages.page().lines[i].note = e.read(c).value().to_string();
                p.save();
                c.notify()
            }
        })
        .detach();
        e.update(c, |s, c| s.focus(w, c));
        self.note = Some(e);
        self.panel = Panel::None;
        c.notify()
    }
    fn copy(&mut self, i: usize, c: &mut Context<Self>) {
        if let Some(v) = calculation(&self.pages.current().lines[i].input) {
            c.write_to_clipboard(ClipboardItem::new_string(v.copy_value));
            self.message = "已复制".into();
            c.notify()
        }
    }
    fn pad(&mut self, k: &str, w: &mut Window, c: &mut Context<Self>) {
        if k == "=" {
            self.add(None, w, c);
            self.panel = Panel::Pad;
            return;
        }
        let s = self.inputs[self.row].update(c, |s, c| {
            s.focus(w, c);
            if k == "⌫" {
                let r = s.selected_range();
                if r.is_empty() {
                    let t = s.value();
                    if let Some((i, _)) = t[..r.start].char_indices().last() {
                        s.set_selected_range(i..r.start, c)
                    }
                }
                s.replace("", w, c)
            } else {
                s.replace(if k == "−" { "-" } else { k }.to_owned(), w, c)
            }
            s.value().to_string()
        });
        self.message.clear();
        self.pages.page().lines[self.row].input = s;
        self.save();
        c.notify()
    }
    fn rename(&mut self, w: &mut Window, c: &mut Context<Self>) {
        self.pages.page().name = self.name.read(c).value().trim().to_string();
        self.save();
        self.focus(self.row, w, c)
    }
    fn key(&mut self, e: &KeyDownEvent, w: &mut Window, c: &mut Context<Self>) {
        let k = e.keystroke.key.as_str();
        let m = e.keystroke.modifiers;
        let s = self.inputs[self.row].read(c);
        if s.is_composing()
            || self.name.read(c).is_composing()
            || self.note.as_ref().is_some_and(|n| n.read(c).is_composing())
        {
            return;
        }
        if k == "escape" {
            if self.panel != Panel::None || self.note.is_some() {
                self.focus(self.row, w, c)
            } else {
                w.remove_window()
            }
        } else if self.panel == Panel::Rename {
            if k == "enter" {
                self.rename(w, c)
            } else {
                return;
            }
        } else if matches!(
            self.panel,
            Panel::Clear | Panel::Delete | Panel::Erase | Panel::Palette | Panel::Menu
        ) {
            // Do not edit a formula behind a floating confirmation or menu.
        } else if self.note.is_some() {
            if k == "enter" || (k == "b" && m.control) {
                self.focus(self.row, w, c)
            } else {
                return;
            }
        } else if m.control || m.alt {
            match k {
                "b" if m.control => self.edit_note(w, c),
                "n" if m.control => self.create(String::new(), w, c),
                "r" => self.panel = Panel::Clear,
                "c" if m.control
                    && s.selected_range().is_empty()
                    && calculation(&self.line().input).is_some() =>
                {
                    self.copy(self.row, c)
                }
                _ => return,
            }
        } else {
            match k {
                "enter" => self.add(None, w, c),
                "up" if s.selected_range().is_empty() && s.cursor() == 0 && self.row > 0 => {
                    self.focus(self.row - 1, w, c)
                }
                "down"
                    if s.selected_range().is_empty()
                        && s.cursor() == s.value().len()
                        && self.row + 1 < self.inputs.len() =>
                {
                    self.focus(self.row + 1, w, c)
                }
                "backspace" if self.line().empty() && self.inputs.len() > 1 => {
                    let i = self.row;
                    self.pages.page().lines.remove(i);
                    self.reload(w, c);
                    self.focus(i.saturating_sub(1), w, c);
                    self.save()
                }
                _ => return,
            }
        }
        c.stop_propagation();
        w.prevent_default();
        c.notify()
    }

    fn transfer(&mut self, import: bool, w: &mut Window, c: &mut Context<Self>) {
        self.panel = Panel::None;
        let dialog = rfd::FileDialog::new().add_filter("JSON", &["json"]);
        if import {
            if let Some(path) = dialog.pick_file() {
                let res = (|| {
                    if path.metadata().map_err(|e| e.to_string())?.len() > 16 << 20 {
                        return Err("文件超过 16 MiB".to_owned());
                    }
                    let pages = Pages::decode(&std::fs::read(path).map_err(|e| e.to_string())?)?;
                    self.pages.merge(pages)
                })();
                self.message = match res {
                    Ok(()) => {
                        self.reload(w, c);
                        self.save();
                        "已导入".into()
                    }
                    Err(e) => e,
                };
            }
        } else if let Some(path) = dialog.set_file_name("计算稿纸.json").save_file() {
            self.message = match self.pages.save(&path) {
                Ok(()) => "已导出".into(),
                Err(e) => e.to_string(),
            };
        }
    }
    fn toggle(&mut self, p: Panel) {
        self.panel = if self.panel == p { Panel::None } else { p }
    }
    fn confirm(&mut self, w: &mut Window, c: &mut Context<Self>) {
        match self.panel {
            Panel::Erase => self.pages.history.clear(),
            Panel::Clear => self.pages.page().lines = vec![Line::default()],
            Panel::Delete => {
                self.pages.sheets.remove(self.pages.sheet);
                if self.pages.sheets.is_empty() {
                    self.pages.sheets.push(Sheet::new(""))
                }
                self.pages.sheet = self.pages.sheet.min(self.pages.sheets.len() - 1)
            }
            _ => return,
        }
        self.reload(w, c);
        self.save()
    }
}
impl Render for Paper {
    fn render(&mut self, w: &mut Window, c: &mut Context<Self>) -> impl IntoElement {
        let width = f32::from(w.viewport_size().width);
        let rail = (width * 0.188).clamp(140., 215.);
        let top = (width * 0.072).clamp(52., 68.);
        let fs = (width * 0.036).clamp(21., 34.);
        let ans = (width * 0.0458).clamp(26., 43.);
        let color = |a, b| rgb(if self.dark { b } else { a });
        let base = color(0xffffff, 0x171819);
        let bar = color(0xf3f3f3, 0x242527);
        let ink = color(0x26343f, 0xe7ebef);
        let black = color(0x090909, 0xfafafa);
        let muted = color(0x767676, 0xaaaaaa);
        let chip = color(0xdedede, 0x393939);
        let tab = color(0xd8d8d8, 0x444444);
        let row = color(0xf0f0f0, 0x292a2c);
        let shades = [0xe8e3de, 0xffe4c3, 0xdcedff, 0xd9f5e7, 0xede0ff];
        let active = color(
            shades[self.pages.tint],
            [0x413d39, 0x503921, 0x253e57, 0x254635, 0x403553][self.pages.tint],
        );
        macro_rules! click {
            ($id:expr,$act:expr) => {
                h_flex()
                    .id($id)
                    .justify_center()
                    .cursor_pointer()
                    .rounded(px(6.))
                    .hover(move |s| s.bg(tab))
                    .on_click(c.listener(move |p, _, w, c| {
                        let action: fn(&mut Paper, &mut Window, &mut Context<Paper>) = $act;
                        action(p, w, c);
                        c.notify()
                    }))
            };
        }
        macro_rules! icon {
            ($id:literal,$name:expr,$on:expr,$act:expr) => {
                click!($id, $act)
                    .tooltip(|w, c| {
                        gpui_kit::component::tooltip::Tooltip::new(match $id {
                            "palette" => "换色",
                            "pin" => "切换置顶",
                            "clear" => "清空稿纸 · Ctrl+R",
                            "edit" => "行备注 · Ctrl+B",
                            _ => "复制当前行为图片",
                        })
                        .build(w, c)
                    })
                    .w(px(50.))
                    .h(px(34.))
                    .when($on, |s| s.bg(active))
                    .child(lucide_svg($name, 18.).text_color(if $on { black } else { muted }))
            };
        }
        macro_rules! option {
            ($s:literal,$act:expr) => {
                click!($s, $act).w_full().h(px(32.)).child($s)
            };
        }
        let badge = |n: f32| {
            h_flex()
                .justify_center()
                .size(px(n))
                .bg(rgb(0xff9e08))
                .rounded(px(4.))
                .child(lucide_svg("paper-mark", n).text_color(rgb(0xffffff)))
        };
        let header = h_flex()
            .bg(bar)
            .h(px(top))
            .flex_shrink_0()
            .px(px(11.))
            .child(
                h_flex()
                    .bg(chip)
                    .rounded(px(18.))
                    .pl(px(8.))
                    .pr(px(3.))
                    .h(px(32.))
                    .gap(px(4.))
                    .child(badge(18.))
                    .child(div().text_size(px(16.)).child("计算稿纸"))
                    .child(
                        click!("close", |_, w, _| w.remove_window())
                            .size(px(24.))
                            .child(lucide_svg("x", 15.).text_color(muted)),
                    ),
            )
            .child(
                div()
                    .flex_1()
                    .h_full()
                    .on_mouse_down(MouseButton::Left, |e, w, _| {
                        if e.click_count == 2 {
                            w.zoom_window()
                        } else {
                            w.start_window_move()
                        }
                    }),
            )
            .child(
                click!("menu", |p, _, _| p.toggle(Panel::Menu))
                    .size(px(28.))
                    .text_size(px(21.))
                    .text_color(muted)
                    .child("⋮"),
            )
            .child(click!("pad", |p, _, _| p.toggle(Panel::Pad)).child(badge(36.)));
        let mut sheet = v_flex()
            .id("lines")
            .track_scroll(&self.scroll)
            .flex_1()
            .min_h_0()
            .overflow_y_scroll()
            .p(px(2.))
            .gap(px(2.));
        for (i, l) in self.pages.current().lines.iter().enumerate() {
            let selected = i == self.row;
            let val = result(&l.input).unwrap_or_default();
            let mut block = v_flex()
                .id(("line", i))
                .flex_shrink_0()
                .w_full()
                .px(px(13.))
                .pb(px(if l.note.is_empty() { 0. } else { 4. }))
                .bg(if selected { active } else { row })
                .child(
                    Textarea::new(&self.inputs[i])
                        .appearance(false)
                        .p(px(0.))
                        .ml(px(-10.))
                        .text_size(px(if l.input.is_empty() { fs * 0.78 } else { fs }))
                        .line_height(px(fs * 1.14))
                        .text_color(ink),
                )
                .child(
                    h_flex()
                        .id(("answer", i))
                        .w_full()
                        .min_h(px(ans * 1.18))
                        .justify_end()
                        .gap(px(8.))
                        .text_size(px(ans))
                        .line_height(px(ans * 1.18))
                        .font_weight(FontWeight::SEMIBOLD)
                        .child(div().text_color(muted).child("="))
                        .when(!val.is_empty(), |s| {
                            s.cursor_pointer()
                                .child(div().min_w_0().text_color(black).child(val))
                                .on_click(c.listener(move |p, _, w, c| {
                                    p.focus(i, w, c);
                                    p.copy(i, c)
                                }))
                        }),
                );
            if let Some(n) = self.note.as_ref().filter(|_| selected) {
                block = block.child(
                    Input::new(n)
                        .appearance(false)
                        .bg(chip)
                        .text_size(px(13.))
                        .rounded(px(4.)),
                )
            } else if !l.note.is_empty() {
                block = block.child(
                    h_flex().child(
                        div()
                            .id(("note", i))
                            .cursor_pointer()
                            .rounded(px(4.))
                            .bg(rgb(0x767676))
                            .text_color(rgb(0xffffff))
                            .text_size(px(12.))
                            .px(px(8.))
                            .child(l.note.clone())
                            .on_click(c.listener(move |p, _, w, c| {
                                p.row = i;
                                p.note = None;
                                p.edit_note(w, c)
                            })),
                    ),
                )
            }
            sheet = sheet.child(block);
        }
        sheet = sheet.child(
            div()
                .id("blank")
                .flex_1()
                .min_h(px(12.))
                .cursor_pointer()
                .on_click(c.listener(|p, _, w, c| {
                    let i = p.inputs.len() - 1;
                    if p.pages.current().lines[i].empty() {
                        p.focus(i, w, c)
                    } else {
                        p.pages.commit(i);
                        p.row = i;
                        p.add(Some(String::new()), w, c)
                    }
                })),
        );
        let footer = h_flex()
            .justify_center()
            .h(px(46.))
            .flex_shrink_0()
            .child(icon!(
                "palette",
                "palette",
                self.panel == Panel::Palette,
                |p, _, _| p.toggle(Panel::Palette)
            ))
            .child(icon!(
                "pin",
                if self.pinned { "lock" } else { "lock-open" },
                self.pinned,
                |p, _, _| {
                    if set_own_window_topmost(NAME, !p.pinned) {
                        p.pinned = !p.pinned
                    }
                }
            ))
            .child(icon!("clear", "trash-2", false, |p, _, _| p.toggle(Panel::Clear)))
            .child(div().h(px(18.)).w(px(1.)).bg(chip))
            .child(icon!("edit", "pencil", self.note.is_some(), |p, w, c| p
                .edit_note(w, c)))
            .child(div().h(px(18.)).w(px(1.)).bg(chip))
            .child(
                icon!("image", "image", false, |p, _, _| {
                    let l = p.line();
                    if !l.empty() {
                        p.message = if snapshot::copy(l) {
                            "图片已复制"
                        } else {
                            "无法复制图片"
                        }
                        .into()
                    }
                })
                .when(self.line().empty(), |s| s.opacity(0.4)),
            );
        let mut tabs = v_flex().id("tabs").flex_1().min_h_0().overflow_y_scroll();
        if self.history {
            tabs = tabs.child(option!("清空历史", |p, _, _| p.toggle(Panel::Erase)));
            if self.pages.history.is_empty() {
                tabs = tabs.child(div().p(px(8.)).text_color(muted).child("暂无记录"))
            }
            for (i, h) in self.pages.history.iter().enumerate() {
                tabs = tabs.child(
                    v_flex()
                        .flex_shrink_0()
                        .border_b_1()
                        .border_color(chip)
                        .py(px(4.))
                        .child(
                            h_flex()
                                .child(
                                    div()
                                        .flex_1()
                                        .text_size(px(11.))
                                        .text_color(muted)
                                        .child(stamp(h.created_at)),
                                )
                                .child(
                                    div()
                                        .id(("del", i))
                                        .cursor_pointer()
                                        .child(lucide_svg("x", 14.))
                                        .on_click(c.listener(move |p, _, _, c| {
                                            p.pages.history.remove(i);
                                            p.save();
                                            c.notify()
                                        })),
                                ),
                        )
                        .child(
                            v_flex()
                                .id(("hist", i))
                                .cursor_pointer()
                                .hover(move |s| s.bg(tab))
                                .child(h.expression.clone())
                                .child(format!("= {}", h.display_value))
                                .child(
                                    div()
                                        .text_color(muted)
                                        .text_size(px(12.))
                                        .child(h.note.clone()),
                                )
                                .on_click(c.listener(move |p, _, w, c| {
                                    let v = p.pages.history[i].copy_value.clone();
                                    p.add(Some(v), w, c)
                                })),
                        ),
                );
            }
        } else {
            for (i, s) in self.pages.sheets.iter().enumerate() {
                tabs = tabs.child(
                    v_flex()
                        .id(("tab", i))
                        .cursor_pointer()
                        .flex_shrink_0()
                        .rounded(px(6.))
                        .px(px(7.))
                        .py(px(8.))
                        .when(self.pages.sheet == i, |s| s.bg(tab))
                        .hover(move |s| s.bg(chip))
                        .when(!s.name.is_empty(), |b| {
                            b.child(div().truncate().child(s.name.clone()))
                        })
                        .child(div().text_size(px(13.)).child(stamp(s.created_at)))
                        .on_click(c.listener(move |p, _, w, c| {
                            p.pages.sheet = i;
                            p.reload(w, c);
                            p.save()
                        })),
                );
            }
        }
        let side = v_flex()
            .flex_shrink_0()
            .w(px(rail))
            .bg(bar)
            .px(px(7.))
            .pt(px(5.))
            .text_size(px(14.))
            .text_color(black)
            .child(tabs)
            .child(
                h_flex()
                    .h(px(46.))
                    .flex_shrink_0()
                    .child(
                        click!("new", |p, w, c| p.create(String::new(), w, c))
                            .border_1()
                            .border_color(ink)
                            .rounded(px(17.))
                            .h(px(32.))
                            .flex_1()
                            .gap(px(4.))
                            .child(lucide_svg("plus", 16.))
                            .child("新稿纸"),
                    )
                    .child(
                        click!("history", |p, _, _| {
                            p.history = !p.history;
                            p.panel = Panel::None
                        })
                        .size(px(34.))
                        .child(
                            lucide_svg("menu", 17.).text_color(if self.history {
                                black
                            } else {
                                muted
                            }),
                        ),
                    ),
            );
        let mut root = v_flex()
            .size_full()
            .relative()
            .bg(base)
            .text_color(ink)
            .text_size(px(14.))
            .child(header)
            .child(
                div()
                    .flex()
                    .flex_1()
                    .min_h_0()
                    .child(v_flex().flex_1().min_w_0().child(sheet).child(footer))
                    .child(side),
            );
        if self.blocked || !self.message.is_empty() {
            root = root.child(
                div()
                    .absolute()
                    .left(px(150.))
                    .top(px(15.))
                    .bg(chip)
                    .rounded(px(5.))
                    .px(px(8.))
                    .child(if self.blocked {
                        "存储异常，未保存，请先导出".to_owned()
                    } else {
                        self.message.clone()
                    }),
            )
        }
        if self.panel != Panel::None {
            let mut popup = v_flex()
                .id("pop")
                .absolute()
                .occlude()
                .rounded(px(9.))
                .shadow_lg()
                .bg(base)
                .border_1()
                .border_color(chip)
                .p(px(8.))
                .w(px(188.))
                .max_h(px(f32::from(w.viewport_size().height) - top - 10.))
                .overflow_y_scroll();
            if self.panel == Panel::Palette {
                popup = popup
                    .bottom(px(46.))
                    .left(px(((width - rail) / 2. - 130.).max(4.)))
                    .w(px(238.))
            } else {
                popup = popup.right(px(10.)).top(px(top))
            }
            popup = match self.panel {
                Panel::Menu => popup
                    .child(option!("重命名", |p, w, c| {
                        p.panel = Panel::Rename;
                        p.name.update(c, |n, c| {
                            n.set_value(p.pages.current().name.clone(), w, c);
                            n.select_all(w, c);
                            n.focus(w, c)
                        })
                    }))
                    .child(option!("最大化 / 还原", |p, w, _| {
                        w.zoom_window();
                        p.panel = Panel::None
                    }))
                    .child(option!("复制结果", |p, _, c| {
                        p.copy(p.row, c);
                        p.panel = Panel::None
                    }))
                    .child(option!("添加空行", |p, w, c| p.add(
                        Some(String::new()),
                        w,
                        c
                    )))
                    .child(option!("计算历史", |p, _, _| {
                        p.history = !p.history;
                        p.panel = Panel::None
                    }))
                    .child(option!("导入稿纸", |p, w, c| p.transfer(true, w, c)))
                    .child(option!("导出稿纸", |p, w, c| p.transfer(false, w, c)))
                    .child(option!("删除稿纸", |p, _, _| p.panel = Panel::Delete)),
                Panel::Rename => popup
                    .child(Input::new(&self.name))
                    .child(option!("保存", |p, w, c| p.rename(w, c))),
                Panel::Palette => {
                    let mut colors = h_flex().justify_between();
                    for (i, b) in shades.into_iter().enumerate() {
                        colors = colors.child(
                            div()
                                .id(("color", i))
                                .cursor_pointer()
                                .size(px(34.))
                                .rounded(px(17.))
                                .bg(rgb(b))
                                .when(i == self.pages.tint, |s| s.border_1().border_color(ink))
                                .on_click(c.listener(move |p, _, _, c| {
                                    p.pages.tint = i;
                                    p.panel = Panel::None;
                                    p.save();
                                    c.notify()
                                })),
                        )
                    }
                    popup.child(colors)
                }
                Panel::Pad => {
                    popup = popup.w(px(226.)).gap(px(4.));
                    for keys in [
                        ["(", ")", "%", "⌫"],
                        ["7", "8", "9", "÷"],
                        ["4", "5", "6", "×"],
                        ["1", "2", "3", "−"],
                        ["0", ".", "=", "+"],
                    ] {
                        let mut line = h_flex().gap(px(4.)).flex_shrink_0();
                        for k in keys {
                            line = line.child(
                                h_flex()
                                    .id(k)
                                    .cursor_pointer()
                                    .flex_1()
                                    .justify_center()
                                    .rounded(px(6.))
                                    .bg(if k == "=" { rgb(0xff9e08) } else { row })
                                    .hover(move |s| s.bg(active))
                                    .text_size(px(19.))
                                    .h(px(39.))
                                    .child(k)
                                    .on_click(c.listener(move |p, _, w, c| p.pad(k, w, c))),
                            )
                        }
                        popup = popup.child(line)
                    }
                    popup
                }
                _ => popup
                    .child(match self.panel {
                        Panel::Delete => "删除当前稿纸？",
                        Panel::Clear => "清空本张稿纸？",
                        _ => "清空所有计算历史？",
                    })
                    .child(option!("确认", |p, w, c| p.confirm(w, c)))
                    .child(option!("取消", |p, w, c| p.focus(p.row, w, c))),
            };
            root = root
                .child(
                    div()
                        .id("dismiss")
                        .absolute()
                        .inset_0()
                        .occlude()
                        .on_click(c.listener(|p, _, w, c| p.focus(p.row, w, c))),
                )
                .child(popup);
        }
        root
    }
}
#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn migrate() {
        let dir = tempfile::tempdir().unwrap();
        let file = dir.path().join("paper.json");
        let old = file.with_file_name("workbench.json");
        let raw = r##"{"sheets":["","2*4 # 备注\n9"],"names":["","旧稿纸"],"sheet":1,"history":["1+2"]}"##;
        std::fs::write(&old, raw).unwrap();
        let mut p = Pages::load(&file).unwrap();
        assert_eq!(p.current().lines[0].note, "备注");
        assert_eq!(p.history[0].copy_value, "3");
        p.commit(0);
        p.save(&file).unwrap();
        let q = Pages::load(&file).unwrap();
        assert_eq!(q.history[0].copy_value, "8");
        assert_eq!(q.current().name, "旧稿纸");
        assert_eq!(std::fs::read_to_string(old).unwrap(), raw);
    }
    #[test]
    fn original() {
        let mut p=Pages::decode(br#"{"activeSheetId":"b","sheets":[{"id":"a","lines":[]},{"id":"b","lines":[{"input":"55+88+7689*543"}]}]}"#).unwrap();
        assert_eq!(p.sheet, 1);
        assert_eq!(p.commit(0), "4175270");
        assert_eq!(p.history[0].display_value, "4,175,270");
        assert!(Pages::decode(b"{}").is_err());
    }
    #[test]
    fn import_limits_and_data_safety() {
        let mut p = Pages::blank();
        p.page().lines[0].input = "12*5".into();
        for _ in 1..50 {
            p.merge(Pages::blank()).unwrap();
        }
        assert!(p.merge(Pages::blank()).is_err());
        assert_eq!(p.sheets.len(), 50);
        assert_eq!(p.sheets[0].lines[0].input, "12*5");
        let dir = tempfile::tempdir().unwrap();
        let file = dir.path().join("paper.json");
        std::fs::write(&file, b"invalid").unwrap();
        assert!(Pages::load(&file).is_err());
        assert_eq!(std::fs::read(&file).unwrap(), b"invalid");
    }
    #[test]
    fn history() {
        let mut p = Pages::blank();
        for n in 0..305 {
            p.page().lines[0].input = format!("{n}+1");
            p.commit(0);
        }
        p.commit(0);
        assert_eq!(p.history.len(), 300);
        assert_eq!(p.history[0].copy_value, "305")
    }
}
