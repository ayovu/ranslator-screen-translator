//! QR codes in the Search area overlay, read on this computer.
//!
//! The native overlay writes the selected area (or the whole frozen screen) as a grayscale PGM
//! file and sends `visual_search_qr` {id, path}. The worker (see [`super::visual_search`])
//! replies `visual_search_qr_codes` {id, codes} with one entry per code, in reading order:
//!
//! * `kind`: one of `url`, `wifi`, `otp`, `contact`, `email`, `phone`, `sms`, `uri` or `text`;
//! * `text`: the code's whole content, for Copy;
//! * `corners`: four `[x, y]` points in pixels of the file, clockwise from the code's top left;
//! * `fields`: `{name, value}` pairs that summarize a structured code;
//! * `url` (only `url`): the web address that may be offered to a browser;
//! * `password` (only `wifi`): shown masked. A `wifi` or `otp` code also has `secret: true`.
//!
//! No code makes a network request, and nothing is opened from here. Contents can be Wi-Fi
//! passwords, one-time password secrets or private links, so they never go into a log or an error
//! message, and [`Code`] prints none of it with `{:?}`.
use rqrr::PreparedImage;
use serde_json::{Value, json};
use std::{
    fmt,
    panic::{AssertUnwindSafe, catch_unwind},
    sync::atomic::{AtomicBool, Ordering},
};

/// More codes than this in one image are not listed.
const CODES_LIMIT: usize = 32;
/// The largest image read, in pixels: twice an 8K screen.
const PIXELS_LIMIT: usize = 2 * 7680 * 4320;

/// Images above this size are checked for noise first (see [`find`]).
const NOISE_CHECK_PIXELS: usize = 500_000;

/// One gray byte per pixel, 0 black to 255 white.
#[derive(Clone)]
pub struct Gray {
    width: usize,
    height: usize,
    pixels: Vec<u8>,
}
impl Gray {
    /// `None` when `pixels` does not hold `width` × `height` bytes, or the image is empty or
    /// implausibly large.
    pub fn new(width: usize, height: usize, pixels: Vec<u8>) -> Option<Self> {
        let size = width
            .checked_mul(height)
            .filter(|size| (1..=PIXELS_LIMIT).contains(size))?;
        (pixels.len() == size).then_some(Self {
            width,
            height,
            pixels,
        })
    }
    /// Reads a binary PGM (`P5`) with 8 bits per pixel, as Qt writes it.
    pub fn from_pgm(bytes: &[u8]) -> Option<Self> {
        let mut rest = bytes.strip_prefix(b"P5")?;
        let mut header = [0usize; 3];
        for value in &mut header {
            loop {
                rest = rest.trim_ascii_start();
                if !rest.starts_with(b"#") {
                    break;
                }
                rest = &rest[rest.iter().position(|byte| *byte == b'\n')?..];
            }
            let digits = rest.iter().take_while(|byte| byte.is_ascii_digit()).count();
            *value = std::str::from_utf8(&rest[..digits]).ok()?.parse().ok()?;
            rest = &rest[digits..];
        }
        let [width, height, 255] = header else {
            return None;
        };
        // One whitespace byte separates the header from the pixels.
        Self::new(width, height, rest.get(1..)?.to_vec())
    }
    fn inverted(&self) -> Self {
        Self {
            pixels: self.pixels.iter().map(|value| 255 - value).collect(),
            ..*self
        }
    }
    /// The image `scale` times as large, interpolated between pixel centres.
    fn enlarged(&self, scale: usize) -> Self {
        let (width, height) = (self.width * scale, self.height * scale);
        // Source index, next index and weight (of 256) for each target column or row.
        let steps = |length: usize, target: usize| -> Vec<(usize, usize, u32)> {
            (0..target)
                .map(|at| {
                    let position = ((at as f32 + 0.5) / scale as f32 - 0.5).max(0.0);
                    let from = (position as usize).min(length - 1);
                    let weight = ((position - from as f32) * 256.0) as u32;
                    (from, (from + 1).min(length - 1), weight.min(256))
                })
                .collect()
        };
        let columns = steps(self.width, width);
        let mut pixels = Vec::with_capacity(width * height);
        for (top, bottom, down) in steps(self.height, height) {
            let top = &self.pixels[top * self.width..][..self.width];
            let bottom = &self.pixels[bottom * self.width..][..self.width];
            for &(left, right, across) in &columns {
                let mix = |row: &[u8]| {
                    u32::from(row[left]) * (256 - across) + u32::from(row[right]) * across
                };
                pixels.push(((mix(top) * (256 - down) + mix(bottom) * down) >> 16) as u8);
            }
        }
        Self {
            width,
            height,
            pixels,
        }
    }
    /// Half the size: each pixel the mean of four, which also evens out noise.
    fn halved(&self) -> Self {
        let (width, height) = (self.width / 2, self.height / 2);
        let mut pixels = Vec::with_capacity(width * height);
        for y in 0..height {
            let upper = &self.pixels[2 * y * self.width..][..self.width];
            let lower = &self.pixels[(2 * y + 1) * self.width..][..self.width];
            for x in 0..width {
                let sum: u32 = [
                    upper[2 * x],
                    upper[2 * x + 1],
                    lower[2 * x],
                    lower[2 * x + 1],
                ]
                .iter()
                .map(|value| u32::from(*value))
                .sum();
                pixels.push((sum / 4) as u8);
            }
        }
        Self {
            width,
            height,
            pixels,
        }
    }
    /// Whether the image is mostly noise (film grain, static): more than one pixel in six differs
    /// strongly from its neighbour. Text and pictures stay far below that.
    fn noisy(&self) -> bool {
        let strong = self
            .pixels
            .chunks_exact(self.width)
            .flat_map(|row| row.windows(2))
            .filter(|pair| pair[0].abs_diff(pair[1]) > 40)
            .count();
        strong * 6 > self.pixels.len()
    }
    /// The level of the light parts: nine pixels in ten are not lighter.
    fn light(&self) -> u8 {
        let mut counts = [0usize; 256];
        for value in &self.pixels {
            counts[usize::from(*value)] += 1;
        }
        let mut below = 0;
        for (level, count) in counts.iter().enumerate() {
            below += count;
            if below * 10 >= self.pixels.len() * 9 {
                return level as u8;
            }
        }
        255
    }
}

/// A QR code found in an image.
#[derive(Clone, PartialEq, Eq)]
pub struct Code {
    /// Clockwise from the code's own top left corner, in pixels of the image.
    pub corners: [(i32, i32); 4],
    pub text: String,
}
impl fmt::Debug for Code {
    // The text can be a secret, so only its place and length are printed.
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(
            f,
            "Code {{ {:?}, {} bytes }}",
            self.corners,
            self.text.len()
        )
    }
}
impl Code {
    fn center(&self) -> (i32, i32) {
        let sum = self
            .corners
            .iter()
            .fold((0, 0), |sum, corner| (sum.0 + corner.0, sum.1 + corner.1));
        (sum.0 / 4, sum.1 / 4)
    }
    fn height(&self) -> i32 {
        let rows = self.corners.map(|corner| corner.1);
        rows.iter().max().unwrap_or(&0) - rows.iter().min().unwrap_or(&0)
    }
    /// Whether both are the same code on the screen, found by two passes.
    fn overlaps(&self, other: &Self) -> bool {
        let (a, b) = (self.center(), other.center());
        (a.0 - b.0).abs().max((a.1 - b.1).abs()) < self.height().max(other.height()) / 2
    }
    /// The message entry for the native side.
    pub fn message(&self) -> Value {
        let mut message = describe(&self.text);
        message["text"] = json!(self.text);
        message["corners"] = json!(self.corners.map(|(x, y)| [x, y]));
        message
    }
}

fn text_of(bytes: Vec<u8>) -> String {
    match String::from_utf8(bytes) {
        Ok(text) => text.trim_start_matches('\u{feff}').to_owned(),
        // ISO 8859-1, the encoding QR codes had before UTF-8 became usual.
        Err(error) => error.into_bytes().into_iter().map(char::from).collect(),
    }
}

/// Codes with dark modules on a light ground in `image`, which was scaled by `scale`; and
/// whether something looked like a code but could not be read.
fn pass(image: &Gray, scale: f32) -> (Vec<Code>, bool) {
    // A selection often cuts off the quiet zone a code needs around it. The border continues
    // the light ground, not white: on a gray page white would make the ground look dark.
    let border = (image.width.min(image.height) / 5).clamp(8, 64);
    let ground = image.light();
    let mut prepared = PreparedImage::prepare_from_greyscale(
        image.width + 2 * border,
        image.height + 2 * border,
        |x, y| {
            let inside =
                |at: usize, length: usize| at.checked_sub(border).filter(|at| *at < length);
            match (inside(x, image.width), inside(y, image.height)) {
                (Some(x), Some(y)) => image.pixels[y * image.width + x],
                _ => ground,
            }
        },
    );
    let (mut codes, mut unread) = (Vec::new(), false);
    for grid in prepared.detect_grids() {
        let mut bytes = Vec::new();
        if grid.decode_to(&mut bytes).is_err() || bytes.is_empty() {
            unread = true;
            continue;
        }
        let place = |value: i32| ((value - border as i32) as f32 / scale).round() as i32;
        codes.push(Code {
            corners: grid.bounds.map(|point| (place(point.x), place(point.y))),
            text: text_of(bytes),
        });
    }
    (codes, unread)
}

/// Finds the QR codes in `image`, in reading order: dark on light and light on dark (dark
/// themes), with or without the quiet zone. Returns nothing once `cancel` is set. Images that
/// hold no code, however small or broken, return an empty list.
pub fn find(image: &Gray, cancel: &AtomicBool) -> Vec<Code> {
    // The decoder follows every dark speck. On a whole screen of static that takes a minute, so
    // the noise is evened out first, which a code large enough to be read survives.
    if image.width * image.height > NOISE_CHECK_PIXELS && image.noisy() {
        let mut found = find(&image.halved(), cancel);
        for code in &mut found {
            code.corners = code.corners.map(|(x, y)| (2 * x, 2 * y));
        }
        return found;
    }
    let mut found: Vec<Code> = Vec::new();
    let size = image.width * image.height;
    // Codes drawn with one or two pixels per module are read enlarged, and blurred or noisy
    // ones reduced. Only when the image as it is did not settle it.
    let scales = [
        (1.0, true),
        (2.0, size <= 4_500_000),
        (3.0, size <= 1_000_000),
        (0.5, image.width.min(image.height) >= 200),
    ];
    for (scale, _) in scales.into_iter().filter(|(_, useful)| *useful) {
        if cancel.load(Ordering::Relaxed) {
            return Vec::new();
        }
        let dark_on_light = match scale {
            1.0 => image.clone(),
            0.5 => image.halved(),
            _ => image.enlarged(scale as usize),
        };
        let mut settled = true;
        for inverted in [false, true] {
            if cancel.load(Ordering::Relaxed) {
                return Vec::new();
            }
            // The decoder works on arbitrary pixels; should it ever fail on some, this pass
            // finds nothing instead of ending the worker.
            let result = catch_unwind(AssertUnwindSafe(|| {
                if inverted {
                    pass(&dark_on_light.inverted(), scale)
                } else {
                    pass(&dark_on_light, scale)
                }
            }));
            let (codes, unread) = result.unwrap_or((Vec::new(), true));
            settled &= !unread;
            for code in codes {
                if !found.iter().any(|other| other.overlaps(&code)) {
                    found.push(code);
                }
            }
        }
        if settled && !found.is_empty() {
            break;
        }
    }
    reading_order(found)
}

/// Row by row, each from left to right. Codes whose centres are less than half a code apart
/// vertically share a row.
fn reading_order(mut codes: Vec<Code>) -> Vec<Code> {
    codes.sort_by_key(|code| code.center().1);
    let mut rows: Vec<Vec<Code>> = Vec::new();
    for code in codes {
        match rows.last_mut() {
            Some(row) if code.center().1 - row[0].center().1 < row[0].height() / 2 => {
                row.push(code);
            }
            _ => rows.push(vec![code]),
        }
    }
    for row in &mut rows {
        row.sort_by_key(|code| code.center().0);
    }
    rows.into_iter().flatten().take(CODES_LIMIT).collect()
}

/// `text` without `prefix`, whatever the letter case.
fn after<'a>(text: &'a str, prefix: &str) -> Option<&'a str> {
    let head = text.get(..prefix.len())?;
    head.eq_ignore_ascii_case(prefix)
        .then(|| &text[prefix.len()..])
}

/// Characters that are invisible or reorder the text around them, so an address containing them
/// is not what it seems.
fn deceptive(character: char) -> bool {
    character.is_control()
        || character.is_whitespace()
        || matches!(character,
            '\u{ad}' | '\u{61c}' | '\u{180e}' | '\u{200b}'..='\u{200f}' | '\u{202a}'..='\u{202e}'
            | '\u{2060}'..='\u{206f}' | '\u{feff}' | '\u{fff9}'..='\u{fffb}')
}

/// The web address in `text`, if that is all it holds: `http` or `https`, with a host. Other
/// schemes (`file:`, `javascript:`, `data:`…) are never offered to a browser, nor addresses that
/// browsers read differently from how they look: with spaces, invisible or text direction
/// characters, or a backslash (which browsers treat as `/`).
pub fn web_url(text: &str) -> Option<String> {
    let text = text.trim();
    let rest = after(text, "https://").or_else(|| after(text, "http://"))?;
    if text.contains(|character| deceptive(character) || character == '\\') {
        return None;
    }
    let authority = rest.split(['/', '?', '#']).next()?;
    let host = authority.rsplit('@').next()?;
    let host = match host.strip_prefix('[') {
        Some(address) => address.split_once(']')?.0,
        None => host.split(':').next()?,
    };
    (!host.is_empty()).then(|| text.to_owned())
}

/// Decodes `%41`, or `=41` with `marker` `=` (quoted-printable in old vCards).
fn unescape_bytes(text: &str, marker: u8) -> String {
    let bytes = text.as_bytes();
    let mut decoded = Vec::with_capacity(bytes.len());
    let mut at = 0;
    while at < bytes.len() {
        let hex = |offset: usize| {
            bytes
                .get(at + offset)
                .and_then(|byte| char::from(*byte).to_digit(16))
        };
        if let (true, Some(high), Some(low)) = (bytes[at] == marker, hex(1), hex(2)) {
            decoded.push((high * 16 + low) as u8);
            at += 3;
        } else {
            decoded.push(bytes[at]);
            at += 1;
        }
    }
    String::from_utf8_lossy(&decoded).into_owned()
}
fn percent_decoded(text: &str) -> String {
    unescape_bytes(text, b'%')
}

/// Splits at `separator`, except where a backslash escapes it. The escapes stay.
fn split_escaped(text: &str, separator: char) -> Vec<&str> {
    let (mut parts, mut start, mut escaped) = (Vec::new(), 0, false);
    for (at, character) in text.char_indices() {
        if escaped {
            escaped = false;
        } else if character == '\\' {
            escaped = true;
        } else if character == separator {
            parts.push(&text[start..at]);
            start = at + character.len_utf8();
        }
    }
    parts.push(&text[start..]);
    parts
}
/// Removes the backslashes that escape a character; `\n` is a line break where `lines` is set.
fn unescaped(text: &str, lines: bool) -> String {
    let mut result = String::with_capacity(text.len());
    let mut characters = text.chars();
    while let Some(character) = characters.next() {
        if character != '\\' {
            result.push(character);
            continue;
        }
        match characters.next() {
            Some('n' | 'N') if lines => result.push('\n'),
            Some(next) => result.push(next),
            None => result.push('\\'),
        }
    }
    result
}
/// `KEY:value;KEY:value;;`, the form of `WIFI:`, `MECARD:` and `MATMSG:` codes.
fn pairs(text: &str) -> Vec<(String, &str)> {
    split_escaped(text, ';')
        .into_iter()
        .filter_map(|part| part.split_once(':'))
        .map(|(key, value)| (key.trim().to_ascii_uppercase(), value))
        .collect()
}

/// The `fields` of a message; empty values are left out.
#[derive(Default)]
struct Fields(Vec<Value>);
impl Fields {
    fn add(&mut self, name: &str, value: &str) {
        let value = value.trim();
        if !value.is_empty() {
            self.0.push(json!({"name":name, "value":value}));
        }
    }
    fn message(self, kind: &str) -> Value {
        json!({"kind":kind, "fields":self.0})
    }
}

/// `WIFI:T:WPA;S:name;P:password;H:true;;`, fields in any order.
fn wifi(rest: &str) -> Value {
    // A value in quotes that would otherwise read as hexadecimal digits: "ABCD" is the name.
    let plain = |value: &str| {
        let quoted = value
            .strip_prefix('"')
            .and_then(|value| value.strip_suffix('"'))
            .filter(|inner| {
                !inner.is_empty() && inner.bytes().all(|byte| byte.is_ascii_hexdigit())
            });
        unescaped(quoted.unwrap_or(value), false)
    };
    let pairs = pairs(rest);
    let value = |key: &str| {
        pairs
            .iter()
            .find(|(name, _)| name == key)
            .map(|(_, value)| plain(value))
            .unwrap_or_default()
    };
    let password = value("P");
    let kind = value("T").to_ascii_uppercase();
    let security = match kind.as_str() {
        "" | "NOPASS" if password.is_empty() => "open",
        "" | "NOPASS" => "password",
        "WEP" => "wep",
        "SAE" | "WPA3" => "wpa3",
        _ if kind.contains("EAP") => "eap",
        _ if kind.starts_with("WPA") => "wpa",
        _ => "password",
    };
    // Spaces are part of a network's name, so it is not trimmed like the other fields.
    let mut fields = vec![
        json!({"name":"ssid", "value":value("S")}),
        json!({"name":"security", "value":security}),
    ];
    let identity = value("I");
    if !identity.is_empty() {
        fields.push(json!({"name":"identity", "value":identity}));
    }
    if value("H").eq_ignore_ascii_case("true") {
        fields.push(json!({"name":"hidden", "value":"true"}));
    }
    json!({"kind":"wifi", "fields":fields, "password":password, "secret":true})
}

/// `otpauth://totp/Issuer:account?secret=…&issuer=…`. The secret is not taken apart: only the
/// whole code can be shown and copied, and an authenticator app needs all of it.
fn otp(rest: &str) -> Value {
    let (path, query) = rest.split_once('?').unwrap_or((rest, ""));
    let label = percent_decoded(path.split_once('/').map_or("", |(_, label)| label));
    let (prefix, account) = label.split_once(':').unwrap_or(("", &label));
    let issuer = query
        .split('&')
        .filter_map(|part| part.split_once('='))
        .find(|(key, _)| key.eq_ignore_ascii_case("issuer"))
        .map(|(_, value)| percent_decoded(&value.replace('+', " ")))
        .filter(|issuer| !issuer.trim().is_empty())
        .unwrap_or_else(|| prefix.to_owned());
    let mut fields = Fields::default();
    fields.add("issuer", &issuer);
    fields.add("account", account);
    let mut message = fields.message("otp");
    message["secret"] = json!(true);
    message
}

fn mailto(rest: &str) -> Value {
    let (to, query) = rest.split_once('?').unwrap_or((rest, ""));
    let mut fields = Fields::default();
    fields.add("email", &percent_decoded(to));
    for name in ["cc", "subject", "body"] {
        for (key, value) in query.split('&').filter_map(|part| part.split_once('=')) {
            if key.eq_ignore_ascii_case(name) {
                fields.add(name, &percent_decoded(value));
            }
        }
    }
    fields.message("email")
}

fn mecard(rest: &str) -> Value {
    let pairs = pairs(rest);
    let mut fields = Fields::default();
    for (key, name) in [
        ("N", "name"),
        ("ORG", "organization"),
        ("TEL", "phone"),
        ("EMAIL", "email"),
        ("URL", "website"),
        ("ADR", "address"),
        ("NOTE", "note"),
    ] {
        for (_, value) in pairs.iter().filter(|(found, _)| found == key) {
            if key == "N" {
                // "Last,First"
                let parts: Vec<_> = split_escaped(value, ',')
                    .into_iter()
                    .rev()
                    .map(|part| unescaped(part.trim(), false))
                    .collect();
                fields.add(name, &parts.join(" "));
            } else {
                fields.add(name, &unescaped(value, false));
            }
        }
    }
    fields.message("contact")
}

fn vcard(text: &str) -> Value {
    // A line that starts with a space or tab continues the one before.
    let unfolded = text
        .replace("\r\n", "\n")
        .replace("\n ", "")
        .replace("\n\t", "");
    let lines: Vec<(String, String)> = unfolded
        .lines()
        .filter_map(|line| {
            let (name, value) = line.split_once(':')?;
            let name = name.to_ascii_uppercase();
            let mut value = value.to_owned();
            if name.contains("QUOTED-PRINTABLE") {
                value = unescape_bytes(&value, b'=');
            }
            // "item1.TEL;TYPE=CELL" is TEL.
            let key = name.split(';').next()?.rsplit('.').next()?.to_owned();
            Some((key, value))
        })
        .collect();
    // Components such as street;city;country, without the empty ones.
    let joined = |value: &str, separator: &str| {
        split_escaped(value, ';')
            .into_iter()
            .map(|part| unescaped(part.trim(), true))
            .filter(|part| !part.is_empty())
            .collect::<Vec<_>>()
            .join(separator)
    };
    let mut fields = Fields::default();
    let named = |key: &'static str| lines.iter().filter(move |(found, _)| found == key);
    if let Some((_, name)) = named("FN").find(|(_, name)| !name.trim().is_empty()) {
        fields.add("name", &unescaped(name, true));
    } else if let Some((_, name)) = named("N").next() {
        // "Last;First;Middle;Prefix;Suffix"
        let mut parts = split_escaped(name, ';');
        if parts.len() > 1 {
            parts.swap(0, 1);
        }
        fields.add("name", &joined(&parts.join(";"), " "));
    }
    for (key, name) in [
        ("ORG", "organization"),
        ("TITLE", "job"),
        ("TEL", "phone"),
        ("EMAIL", "email"),
        ("URL", "website"),
        ("ADR", "address"),
        ("NOTE", "note"),
    ] {
        for (_, value) in named(key) {
            if matches!(key, "ORG" | "ADR") {
                fields.add(name, &joined(value, ", "));
            } else {
                fields.add(name, &unescaped(value, true));
            }
        }
    }
    fields.message("contact")
}

/// Whether `text` is one address with a scheme, such as `geo:52.5,13.4` or `file:///etc/hosts`,
/// rather than a sentence with a colon.
fn is_uri(text: &str) -> bool {
    let Some((scheme, rest)) = text.split_once(':') else {
        return false;
    };
    scheme.len() > 1
        && scheme.starts_with(|first: char| first.is_ascii_alphabetic())
        && scheme
            .bytes()
            .all(|byte| byte.is_ascii_alphanumeric() || b"+-.".contains(&byte))
        && !rest.is_empty()
        && !rest.contains(char::is_whitespace)
}

/// What a code with this content is: `kind`, `fields` and the values only some kinds have (see
/// the module documentation).
pub fn describe(text: &str) -> Value {
    let text = text.trim();
    if let Some(url) = web_url(text) {
        return json!({"kind":"url", "fields":[], "url":url});
    }
    if let Some(rest) = after(text, "WIFI:") {
        return wifi(rest);
    }
    if let Some(rest) = after(text, "otpauth://") {
        return otp(rest);
    }
    // Several accounts exported from an authenticator app at once.
    if after(text, "otpauth-migration:").is_some() {
        return json!({"kind":"otp", "fields":[], "secret":true});
    }
    let structured = if after(text, "BEGIN:VCARD").is_some() {
        vcard(text)
    } else if let Some(rest) = after(text, "MECARD:") {
        mecard(rest)
    } else if let Some(rest) = after(text, "mailto:") {
        mailto(rest)
    } else if let Some(rest) = after(text, "MATMSG:") {
        let mut fields = Fields::default();
        for (key, name) in [("TO", "email"), ("SUB", "subject"), ("BODY", "body")] {
            for (_, value) in pairs(rest).iter().filter(|(found, _)| found == key) {
                fields.add(name, &unescaped(value, false));
            }
        }
        fields.message("email")
    } else if let Some(number) = after(text, "tel:") {
        let mut fields = Fields::default();
        fields.add("phone", &percent_decoded(number));
        fields.message("phone")
    } else if let Some(rest) = after(text, "smsto:").or_else(|| after(text, "sms:")) {
        // "smsto:number:text" or "sms:number?body=text"
        let (number, body) = match rest.split_once("?body=") {
            Some((number, body)) => (number, percent_decoded(body)),
            None => {
                let (number, body) = rest.split_once(':').unwrap_or((rest, ""));
                (number, body.to_owned())
            }
        };
        let mut fields = Fields::default();
        fields.add("phone", &percent_decoded(number));
        fields.add("body", &body);
        fields.message("sms")
    } else {
        Value::Null
    };
    // A structured code without anything to summarize is shown as it is.
    if structured["fields"]
        .as_array()
        .is_some_and(|fields| !fields.is_empty())
    {
        return structured;
    }
    json!({"kind":if is_uri(text) { "uri" } else { "text" }, "fields":[]})
}
