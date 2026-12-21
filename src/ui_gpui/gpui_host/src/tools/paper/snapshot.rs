//! Render a line off-screen, without capturing any other window or screen pixels.
use super::*;
#[repr(C)]
struct Rect {
    left: i32,
    top: i32,
    right: i32,
    bottom: i32,
}
#[link(name = "gdi32")]
extern "system" {
    fn CreateCompatibleDC(dc: isize) -> isize;
    fn DeleteDC(dc: isize) -> i32;
    fn CreateDIBSection(
        dc: isize,
        info: *const u32,
        usage: u32,
        bits: *mut *mut u8,
        map: isize,
        offset: u32,
    ) -> isize;
    fn CreateFontW(
        h: i32,
        w: i32,
        esc: i32,
        ori: i32,
        weight: i32,
        it: u32,
        ul: u32,
        strike: u32,
        charset: u32,
        out: u32,
        clip: u32,
        quality: u32,
        pitch: u32,
        face: *const u16,
    ) -> isize;
    fn SelectObject(dc: isize, obj: isize) -> isize;
    fn DeleteObject(obj: isize) -> i32;
    fn SetTextColor(dc: isize, color: u32) -> u32;
    fn SetBkMode(dc: isize, mode: i32) -> i32;
    fn GdiFlush() -> i32;
}
#[link(name = "user32")]
extern "system" {
    fn DrawTextW(dc: isize, text: *const u16, len: i32, r: *mut Rect, flags: u32) -> i32;
    fn OpenClipboard(hwnd: isize) -> i32;
    fn EmptyClipboard() -> i32;
    fn SetClipboardData(fmt: u32, handle: isize) -> isize;
    fn CloseClipboard() -> i32;
}
#[link(name = "kernel32")]
extern "system" {
    fn GlobalAlloc(flags: u32, bytes: usize) -> isize;
    fn GlobalLock(h: isize) -> *mut u8;
    fn GlobalUnlock(h: isize) -> i32;
    fn GlobalFree(h: isize) -> isize;
}
const WIDTH: usize = 1000;
unsafe fn paint(dc: isize, rows: &[(&str, i32, u32)], measure: bool) -> i32 {
    let face: Vec<u16> = "Microsoft YaHei UI\0".encode_utf16().collect();
    let mut y = 25;
    for (i, &(s, size, color)) in rows.iter().enumerate() {
        if s.is_empty() {
            continue;
        }
        let text: Vec<_> = s.encode_utf16().collect();
        let f = CreateFontW(
            -size,
            0,
            0,
            0,
            if i == 1 { 600 } else { 400 },
            0,
            0,
            0,
            1,
            0,
            0,
            4,
            0,
            face.as_ptr(),
        );
        if f == 0 {
            return 0;
        }
        let prev = SelectObject(dc, f);
        SetTextColor(dc, color);
        SetBkMode(dc, 1);
        let mut rect = Rect {
            left: 30,
            top: y,
            right: WIDTH as i32 - 30,
            bottom: 8192,
        };
        // DT_EDITCONTROL wraps long unbroken expressions. DT_RTLREADING
        // would reverse the order of operands and move the equals sign.
        let h = DrawTextW(
            dc,
            text.as_ptr(),
            text.len() as i32,
            &mut rect,
            0x2000 | 0x800 | 0x10 | if i == 1 { 2 } else { 0 } | if measure { 0x400 } else { 0 },
        );
        SelectObject(dc, prev);
        DeleteObject(f);
        if h <= 0 || h > 8192 - y - 50 {
            return 0;
        }
        y += h + 14;
    }
    y + 12
}
pub(super) fn copy(line: &Line) -> bool {
    let value = result(&line.input)
        .map(|v| format!("= {v}"))
        .unwrap_or_default();
    let rows = [
        (line.input.as_str(), 42, 0x3f3426),
        (value.as_str(), 56, 0x090909),
        (line.note.as_str(), 28, 0x767676),
    ];
    let hwnd = crate::window_shell::find_own_window_hwnd_u64(NAME) as isize;
    if hwnd == 0 || line.input.len() + line.note.len() > 32768 {
        return false;
    }
    // A top-down 32-bit BI_RGB DIB. Clipboard ownership transfers only on success.
    unsafe {
        let dc = CreateCompatibleDC(0);
        if dc == 0 {
            return false;
        }
        let h = paint(dc, &rows, true);
        if h == 0 {
            DeleteDC(dc);
            return false;
        }
        let len = WIDTH * h as usize * 4;
        let header = [
            40u32,
            WIDTH as u32,
            (-h) as u32,
            0x00200001,
            0,
            len as u32,
            0,
            0,
            0,
            0,
            0,
            0,
            0,
        ];
        let mut bits = std::ptr::null_mut();
        let bmp = CreateDIBSection(dc, header.as_ptr(), 0, &mut bits, 0, 0);
        if bmp == 0 {
            DeleteDC(dc);
            return false;
        }
        let old = SelectObject(dc, bmp);
        bits.write_bytes(255, len);
        let drawn = paint(dc, &rows, false) > 0;
        GdiFlush();
        let mem = GlobalAlloc(2, len + 40);
        let dst = GlobalLock(mem);
        if !dst.is_null() {
            std::ptr::copy_nonoverlapping(header.as_ptr().cast::<u8>(), dst, 40);
            std::ptr::copy_nonoverlapping(bits, dst.add(40), len);
            for alpha in std::slice::from_raw_parts_mut(dst.add(40), len)
                .iter_mut()
                .skip(3)
                .step_by(4)
            {
                *alpha = 255
            }
            GlobalUnlock(mem);
        }
        SelectObject(dc, old);
        DeleteObject(bmp);
        DeleteDC(dc);
        if drawn && !dst.is_null() && OpenClipboard(hwnd) != 0 {
            let ok = EmptyClipboard() != 0 && SetClipboardData(8, mem) != 0;
            CloseClipboard();
            if ok {
                return true;
            }
        }
        GlobalFree(mem);
        false
    }
}
