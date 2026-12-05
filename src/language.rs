use isolang::Language;

pub fn normalize(value: &str) -> String {
    let value = value.trim().to_lowercase();
    let base = value.split(['-', '_']).next().unwrap_or(&value);
    let lang = Language::from_639_1(base)
        .or_else(|| Language::from_639_3(base))
        .or_else(|| {
            isolang::languages().find(|language| language.to_name().eq_ignore_ascii_case(&value))
        });
    lang.map(|l| l.to_639_1().unwrap_or(l.to_639_3()).to_owned())
        .unwrap_or(value)
}
/// The language of `text` only when whatlang is confident about it.
pub fn detect_reliable(text: &str) -> Option<String> {
    whatlang::detect(text)
        .filter(whatlang::Info::is_reliable)
        .map(|info| normalize(info.lang().code()))
}
pub fn detect(text: &str) -> Option<String> {
    whatlang::detect(text).map(|info| normalize(info.lang().code()))
}
/// A whatlang language for a code or name such as `ru`, `rus`, `Russian` or the Tesseract
/// model name `ukr`. Script-qualified models such as `chi_sim` are ignored.
fn whatlang_language(code: &str) -> Option<whatlang::Lang> {
    let code = code.trim().to_lowercase();
    let base = code.split(['-', '_']).next().unwrap_or(&code);
    let language = Language::from_639_1(base)
        .or_else(|| Language::from_639_3(base))
        .or_else(|| Language::from_639_1(&normalize(&code)))?;
    whatlang::Lang::from_code(language.to_639_3())
}
/// Detects the source language of `text`, preferring the user's own languages for short or
/// ambiguous text. whatlang's unrestricted guesses for short strings are mostly noise (it
/// reads "Save" as Turkish and "Настройки" as Bulgarian), so an unreliable guess is replaced
/// by the best match among `candidates` (plus English) when one uses the text's script.
/// Text without letters returns `None`.
pub fn detect_among(text: &str, candidates: &[&str]) -> Option<String> {
    if !text.chars().any(char::is_alphabetic) {
        return None;
    }
    // Letters unique to Ukrainian; whatlang often confuses short Ukrainian with Belarusian.
    if text
        .chars()
        .any(|c| matches!(c, 'ї' | 'Ї' | 'є' | 'Є' | 'ґ' | 'Ґ'))
    {
        return Some("uk".into());
    }
    let guess = whatlang::detect(text)?;
    if guess.is_reliable() {
        return Some(normalize(guess.lang().code()));
    }
    let mut allowed: Vec<whatlang::Lang> = candidates
        .iter()
        .flat_map(|value| value.split('+'))
        .filter_map(whatlang_language)
        .collect();
    allowed.push(whatlang::Lang::Eng);
    allowed.sort_by_key(|language| language.code());
    allowed.dedup();
    let restricted = whatlang::Detector::with_allowlist(allowed.clone())
        .detect(text)
        .filter(|info| allowed.contains(&info.lang()));
    Some(normalize(restricted.unwrap_or(guess).lang().code()))
}
pub fn target(
    source: Option<&str>,
    preferred: &str,
    fallback: &str,
    override_target: Option<&str>,
) -> String {
    if let Some(value) = override_target.filter(|s| !s.trim().is_empty() && *s != "auto") {
        return normalize(value);
    }
    if source.is_some_and(|s| normalize(s) == normalize(preferred)) {
        normalize(fallback)
    } else {
        normalize(preferred)
    }
}
