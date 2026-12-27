//! QR codes drawn by the tests, read back by the Search area decoder. Every payload is synthetic.
use qrcode::{Color, EcLevel, QrCode};
use ranslator::{
    config::Config,
    modes::{self, Context, qr},
};
use serde_json::{Value, json};
use std::{
    sync::{Arc, Mutex, atomic::AtomicBool, mpsc},
    time::Duration,
};

/// A synthetic gray screen.
struct Screen {
    width: usize,
    height: usize,
    pixels: Vec<u8>,
}
impl Screen {
    fn new(width: usize, height: usize, ground: u8) -> Self {
        Self {
            width,
            height,
            pixels: vec![ground; width * height],
        }
    }
    fn fill(&mut self, x: usize, y: usize, width: usize, height: usize, value: u8) {
        for row in y..y + height {
            self.pixels[row * self.width + x..][..width].fill(value);
        }
    }
    /// Draws `text` as a code at (`x`, `y`) without a quiet zone and returns its side in pixels.
    fn code(&mut self, text: &str, (x, y): (usize, usize), module: usize, ink: u8) -> usize {
        let code = QrCode::with_error_correction_level(text, EcLevel::M).unwrap();
        let side = code.width();
        for (at, color) in code.to_colors().into_iter().enumerate() {
            if color == Color::Dark {
                let (column, row) = (at % side, at / side);
                self.fill(x + column * module, y + row * module, module, module, ink);
            }
        }
        side * module
    }
    fn gray(&self) -> qr::Gray {
        qr::Gray::new(self.width, self.height, self.pixels.clone()).unwrap()
    }
    fn texts(&self) -> Vec<String> {
        let codes = qr::find(&self.gray(), &AtomicBool::new(false));
        codes.into_iter().map(|code| code.text).collect()
    }
    fn pgm(&self) -> Vec<u8> {
        let mut file = format!("P5\n{} {}\n255\n", self.width, self.height).into_bytes();
        file.extend_from_slice(&self.pixels);
        file
    }
}
fn side(text: &str) -> usize {
    QrCode::with_error_correction_level(text, EcLevel::M)
        .unwrap()
        .width()
}
/// A code with `quiet` modules around it.
fn drawn(text: &str, module: usize, quiet: usize, ground: u8, ink: u8) -> Screen {
    let size = (side(text) + 2 * quiet) * module;
    let mut screen = Screen::new(size, size, ground);
    screen.code(text, (quiet * module, quiet * module), module, ink);
    screen
}
/// What the native side is told about a code with this content.
fn read(text: &str) -> Value {
    let codes = qr::find(&drawn(text, 4, 4, 255, 0).gray(), &AtomicBool::new(false));
    assert_eq!(codes.len(), 1, "{text}");
    let message = codes[0].message();
    assert_eq!(message["text"], text);
    message
}
fn field<'a>(message: &'a Value, name: &str) -> Vec<&'a str> {
    message["fields"]
        .as_array()
        .unwrap()
        .iter()
        .filter(|field| field["name"] == name)
        .map(|field| field["value"].as_str().unwrap())
        .collect()
}

const LINK: &str = "https://example.com/menu?table=12&lang=en";

#[test]
fn web_links_can_be_opened_whatever_the_letter_case() {
    for text in [
        LINK,
        "http://192.0.2.7:8080/status",
        "HTTPS://EXAMPLE.COM/A",
        "https://user:pass@example.com/",
        "https://[2001:db8::1]/",
        "https://пример.example/путь",
    ] {
        let message = read(text);
        assert_eq!(message["kind"], "url", "{text}");
        assert_eq!(message["url"], text);
        assert!(message["secret"].is_null());
    }
}

#[test]
fn other_schemes_and_deceptive_addresses_are_never_offered_to_a_browser() {
    for text in [
        "file:///etc/passwd",
        "javascript:alert(1)",
        "JavaScript:alert(1)//https://example.com",
        "data:text/html;base64,PHNjcmlwdD4=",
        "sh:rm",
        "ftp://example.com/x",
        "steam://run/1",
        "https://",
        "https:///etc/passwd",
        "https://:80/",
        "https://user@/",
        "https:example.com",
        "http://example.com\\@evil.example/",
        "https://example.com/\u{202e}gpj.exe",
        "https://exam\u{200b}ple.com/",
        "https://example.com/ file",
        "https://example.com/\nfile:///etc/passwd",
        " \u{1}https://example.com",
    ] {
        assert_eq!(qr::web_url(text), None, "{text:?}");
        let message = qr::describe(text);
        assert!(message["url"].is_null(), "{text:?}");
        assert!(["uri", "text"].contains(&message["kind"].as_str().unwrap()));
    }
    assert_eq!(read("file:///etc/passwd")["kind"], "uri");
    assert_eq!(read("javascript:alert(1)")["kind"], "uri");
    // A mail address is summarized, not a web link.
    assert!(read("mailto:someone@example.com")["url"].is_null());
}

#[test]
fn wifi_codes_name_the_network_and_keep_the_password_apart() {
    let message = read(r#"WIFI:T:WPA;S:Caf\;e \:1\\;P:p\;a\:s\\s\,\"w;H:true;;"#);
    assert_eq!(message["kind"], "wifi");
    assert_eq!(message["secret"], true);
    assert_eq!(field(&message, "ssid"), [r"Caf;e :1\"]);
    assert_eq!(field(&message, "security"), ["wpa"]);
    assert_eq!(field(&message, "hidden"), ["true"]);
    assert_eq!(message["password"], r#"p;a:s\s,"w"#);
    assert!(!message["fields"].to_string().contains("p;a"));

    let open = read("WIFI:S:Guest network;T:nopass;;");
    assert_eq!(field(&open, "ssid"), ["Guest network"]);
    assert_eq!(field(&open, "security"), ["open"]);
    assert_eq!(open["password"], "");
    assert!(field(&open, "hidden").is_empty());

    for (text, security) in [
        ("WIFI:S:a;;", "open"),
        ("WIFI:S:a;P:b;;", "password"),
        ("wifi:t:wep;s:a;p:b;;", "wep"),
        ("WIFI:T:SAE;S:a;P:b;;", "wpa3"),
        ("WIFI:T:WPA2;S:a;P:b;H:false;;", "wpa"),
        ("WIFI:T:WPA2-EAP;S:a;I:me;P:b;;", "eap"),
        ("WIFI:P:b;S:a;T:WPA", "wpa"),
    ] {
        let message = qr::describe(text);
        assert_eq!(field(&message, "security"), [security], "{text}");
        assert_eq!(field(&message, "ssid"), ["a"], "{text}");
        assert!(field(&message, "hidden").is_empty());
    }
    // Quotes only mark a name that would read as hexadecimal digits.
    assert_eq!(field(&qr::describe(r#"WIFI:S:"ABCD";;"#), "ssid"), ["ABCD"]);
    assert_eq!(
        field(&qr::describe(r#"WIFI:S:"my net";;"#), "ssid"),
        [r#""my net""#]
    );
}

#[test]
fn one_time_password_codes_are_secret_and_only_name_the_account() {
    let text = "otpauth://totp/Example%20Shop:alice%40example.com?secret=JBSWY3DPEHPK3PXP&issuer=Example+Shop&digits=6";
    let message = read(text);
    assert_eq!(message["kind"], "otp");
    assert_eq!(message["secret"], true);
    assert_eq!(field(&message, "issuer"), ["Example Shop"]);
    assert_eq!(field(&message, "account"), ["alice@example.com"]);
    assert!(!message["fields"].to_string().contains("JBSWY3DPEHPK3PXP"));

    let bare = qr::describe("otpauth://hotp/bob?secret=JBSWY3DPEHPK3PXP&counter=1");
    assert_eq!(field(&bare, "account"), ["bob"]);
    assert!(field(&bare, "issuer").is_empty());
    let export = qr::describe("otpauth-migration://offline?data=AAAA");
    assert_eq!(
        (&export["kind"], &export["secret"]),
        (&json!("otp"), &json!(true))
    );
}

#[test]
fn contents_are_never_printed_for_debugging() {
    let codes = qr::find(
        &drawn("WIFI:S:a;P:hunter2hunter2;;", 4, 4, 255, 0).gray(),
        &AtomicBool::new(false),
    );
    let printed = format!("{codes:?}");
    assert!(
        printed.contains("bytes") && !printed.contains("hunter2"),
        "{printed}"
    );
}

#[test]
fn plain_text_stays_text_in_every_script() {
    for text in [
        "Synthetic poster: doors open at 19:00",
        "Привет, мир! 你好",
        "note:",
        "1234567890",
        "first line\nsecond line",
    ] {
        let message = read(text);
        assert_eq!(message["kind"], "text", "{text}");
        assert_eq!(message["fields"], json!([]));
    }
}

#[test]
fn contacts_mail_and_phone_numbers_are_summarized() {
    let card = read(
        "BEGIN:VCARD\r\nVERSION:3.0\r\nN:Doe;Jane;;Dr.;\r\nORG:Example\\, Inc.;Research\r\nitem1.TEL;TYPE=CELL:+1 555 0100\r\nTEL:+1 555 0101\r\nEMAIL:jane@example.com\r\nADR:;;1 Main St;Springfield;;12345;USA\r\nNOTE:Long\r\n  note\r\nEND:VCARD",
    );
    assert_eq!(card["kind"], "contact");
    assert_eq!(field(&card, "name"), ["Jane Doe Dr."]);
    assert_eq!(field(&card, "organization"), ["Example, Inc., Research"]);
    assert_eq!(field(&card, "phone"), ["+1 555 0100", "+1 555 0101"]);
    assert_eq!(
        field(&card, "address"),
        ["1 Main St, Springfield, 12345, USA"]
    );
    assert_eq!(field(&card, "note"), ["Long note"]);
    let old = qr::describe(
        "BEGIN:VCARD\nFN;CHARSET=UTF-8;ENCODING=QUOTED-PRINTABLE:=D0=90=D0=BD=D0=BD=D0=B0\nEND:VCARD",
    );
    assert_eq!(field(&old, "name"), ["Анна"]);

    let mecard = read(r"MECARD:N:Doe,Jane;TEL:+15550100;EMAIL:jane@example.com;NOTE:a\;b;;");
    assert_eq!(mecard["kind"], "contact");
    assert_eq!(field(&mecard, "name"), ["Jane Doe"]);
    assert_eq!(field(&mecard, "note"), ["a;b"]);

    let mail = read("mailto:jane@example.com?subject=Hello%20there&body=Line%20one");
    assert_eq!(mail["kind"], "email");
    assert_eq!(field(&mail, "email"), ["jane@example.com"]);
    assert_eq!(field(&mail, "subject"), ["Hello there"]);
    assert_eq!(field(&mail, "body"), ["Line one"]);

    assert_eq!(field(&read("tel:+15550100"), "phone"), ["+15550100"]);
    let sms = read("SMSTO:+15550100:See you: 10");
    assert_eq!(
        (sms["kind"].as_str(), field(&sms, "body")),
        (Some("sms"), vec!["See you: 10"])
    );
    // Nothing to summarize: the text itself.
    assert_eq!(qr::describe("BEGIN:VCARD\nEND:VCARD")["kind"], "text");
}

#[test]
fn malformed_contents_never_panic() {
    for text in [
        "",
        " ",
        ":",
        "WIFI:",
        "WIFI:;;;:;",
        r"WIFI:S:\",
        "otpauth://",
        "otpauth://?",
        "mailto:",
        "mailto:%",
        "mailto:%zz%4",
        "MECARD:",
        "MECARD:N:,;;",
        "tel:",
        "sms:",
        "BEGIN:VCARD\n:",
        "MATMSG:",
        "ф",
        "wif",
        "httpsé://",
        "https://[",
        "BEGIN:VCARD\n;;:x\nTEL",
    ] {
        assert!(qr::describe(text)["kind"].is_string(), "{text:?}");
    }
}

#[test]
fn light_on_dark_codes_of_dark_themes_are_read() {
    for (ground, ink) in [(0, 255), (30, 230), (24, 120)] {
        for quiet in [0, 4] {
            assert_eq!(
                drawn(LINK, 4, quiet, ground, ink).texts(),
                [LINK],
                "{ground} {quiet}"
            );
        }
    }
}

#[test]
fn a_crop_without_the_quiet_zone_is_read_at_its_place() {
    for (ground, ink) in [(255, 0), (235, 60), (128, 0), (200, 120)] {
        for module in [2, 3, 4, 8, 13] {
            let screen = drawn(LINK, module, 0, ground, ink);
            let codes = qr::find(&screen.gray(), &AtomicBool::new(false));
            assert_eq!(codes.len(), 1, "ground {ground}, module {module}");
            assert_eq!(codes[0].text, LINK);
            let end = screen.width as i32;
            for (corner, place) in
                codes[0]
                    .corners
                    .iter()
                    .zip([(0, 0), (end, 0), (end, end), (0, end)])
            {
                let limit = 2 * module as i32;
                assert!(
                    (corner.0 - place.0).abs() <= limit && (corner.1 - place.1).abs() <= limit,
                    "module {module}: {corner:?} is not near {place:?}"
                );
            }
        }
    }
}

#[test]
fn several_codes_come_in_reading_order_in_both_polarities() {
    let mut screen = Screen::new(1600, 1000, 245);
    screen.fill(800, 0, 800, 1000, 28);
    let texts = [
        "https://example.com/1",
        "second",
        "tel:+15550100",
        "https://example.com/4",
    ];
    screen.code(texts[0], (120, 130), 6, 10);
    screen.code(texts[1], (1100, 110), 6, 240);
    screen.code(texts[2], (200, 600), 5, 10);
    screen.code(texts[3], (1000, 620), 4, 240);
    assert_eq!(screen.texts(), texts);
}

#[test]
fn small_codes_on_a_whole_screen_are_read() {
    for module in [2, 3] {
        let mut screen = Screen::new(1920, 1080, 250);
        // Lines of "text" and a picture around the code.
        for row in 0..40 {
            for word in 0..60 {
                screen.fill(60 + word * 28, 40 + row * 25, 12 + (word * row) % 13, 9, 70);
            }
        }
        screen.fill(1300, 600, 300, 300, 250);
        screen.code(LINK, (1380, 680), module, 0);
        assert_eq!(screen.texts(), [LINK], "module {module}");
    }
}

#[test]
fn images_without_a_code_find_nothing() {
    assert!(qr::Gray::new(0, 0, vec![]).is_none());
    assert!(qr::Gray::new(4, 4, vec![0; 3]).is_none());
    assert!(qr::Gray::new(usize::MAX, 2, vec![]).is_none());
    for (width, height) in [(1, 1), (1, 40), (40, 1), (3, 3), (17, 16), (400, 300)] {
        for ground in [0, 127, 255] {
            assert!(
                Screen::new(width, height, ground).texts().is_empty(),
                "{width}x{height}"
            );
        }
    }
    // Noise (a large screen of it is evened out first, or it would take a minute), a grid of
    // squares, and half a code.
    for (width, height) in [(300, 200), (1600, 1000)] {
        let mut noise = Screen::new(width, height, 0);
        let mut state = 7u32;
        for pixel in &mut noise.pixels {
            state = state.wrapping_mul(1_103_515_245).wrapping_add(12_345);
            *pixel = (state >> 16) as u8;
        }
        assert!(noise.texts().is_empty());
    }
    let mut squares = Screen::new(400, 400, 255);
    for at in 0..100 {
        squares.fill(at % 10 * 40, at / 10 * 40, 20, 20, 0);
    }
    assert!(squares.texts().is_empty());
    let mut half = drawn(LINK, 6, 4, 255, 0);
    let height = half.height / 2;
    half.pixels.truncate(half.width * height);
    half.height = height;
    assert!(half.texts().is_empty());
}

#[test]
fn pgm_files_are_read_as_qt_writes_them() {
    let screen = drawn(LINK, 3, 4, 255, 0);
    let image = qr::Gray::from_pgm(&screen.pgm()).unwrap();
    assert_eq!(qr::find(&image, &AtomicBool::new(false)).len(), 1);
    assert!(qr::Gray::from_pgm(b"P5 # note\n2 1 255\n\x00\xff").is_some());
    for broken in [
        &b""[..],
        b"P5",
        b"P5\n2 2\n255\n\0",
        b"P6\n1 1\n255\n\0",
        b"P5\n1 1\n65535\n\0\0",
        b"P5\n99999999999999999999 1\n255\n\0",
        b"P5\n-1 1\n255\n\0",
        b"P5 #",
        b"P5\n1 1\n255",
    ] {
        assert!(qr::Gray::from_pgm(broken).is_none(), "{broken:?}");
    }
    assert!(
        qr::find(&image, &AtomicBool::new(true)).is_empty(),
        "cancelled"
    );
}

/// The message round trip, and the file being deleted whatever happens.
#[test]
fn requests_reply_with_the_codes_and_delete_the_file() {
    let directory = tempfile::tempdir().unwrap();
    let config = Config::default();
    let (sender, replies) = mpsc::channel();
    let sender = Mutex::new(sender);
    let context = Context {
        config: &config,
        resolved: &config,
        emit: Arc::new(move |message| sender.lock().unwrap().send(message).unwrap()),
    };
    let ask = |id: &str, content: &[u8]| -> Value {
        let path = directory.path().join(format!("visual-search-{id}.pgm"));
        std::fs::write(&path, content).unwrap();
        let request = json!({"type":"visual_search_qr", "id":id, "path":path.to_str().unwrap()});
        assert!(modes::handle(&context, &request));
        let reply = replies.recv_timeout(Duration::from_secs(20)).unwrap();
        assert!(!path.exists());
        assert_eq!(reply["id"], id);
        reply
    };
    let found = ask("qr-1", &drawn(LINK, 4, 2, 255, 0).pgm());
    assert_eq!(found["type"], "visual_search_qr_codes");
    assert_eq!(found["codes"][0]["url"], LINK);
    assert_eq!(found["codes"][0]["corners"].as_array().unwrap().len(), 4);
    let empty = ask("qr-2", &Screen::new(60, 60, 255).pgm());
    assert_eq!(empty["codes"], json!([]));
    let broken = ask("qr-3", b"not an image");
    assert_eq!(broken["type"], "visual_search_error");
    assert!(
        broken["text"]
            .as_str()
            .unwrap()
            .contains("could not be read")
    );
}
