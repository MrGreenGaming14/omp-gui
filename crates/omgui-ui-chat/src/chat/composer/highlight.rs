use std::ops::Range;

use iced::advanced::text::highlighter::{self, Format};
use iced::{Color, Font, Theme, font};
use omgui_ui_kit::theme::{ColorRole, TextRole as T, for_theme, tokens};

use super::working;

const STOPS: usize = 14;

struct Keyword {
    word: &'static str,
    hue: (f32, f32),
    lightness: Option<(f32, f32)>,
}

const KEYWORDS: [Keyword; 6] = [
    Keyword { word: "ultrathink", hue: (0.0, 330.0), lightness: None },
    Keyword { word: "chillax", hue: (180.0, 235.0), lightness: Some((62.0, 45.0)) },
    Keyword { word: "orchestrate", hue: (150.0, 280.0), lightness: None },
    Keyword { word: "workflowz", hue: (30.0, 150.0), lightness: None },
    Keyword { word: "jevify", hue: (300.0, 420.0), lightness: None },
    Keyword { word: "jammin", hue: (20.0, 320.0), lightness: None },
];

/// The composer chip colour for image `#n` (`chip.1`..`chip.5`, cycling).
pub fn image_color(n: u32) -> Color {
    tokens().color(ColorRole::chip(n))
}

pub fn image_token(n: u32) -> String {
    format!("[Image #{n}]")
}

#[derive(Clone, Copy, Debug, PartialEq, Eq, Default)]
pub struct Settings {
    pub phase: u8,
    /// Line, start column and end column of the predicted ghost text.
    pub ghost: Option<(usize, usize, usize)>,
}

#[derive(Clone, Copy, Debug, PartialEq)]
pub enum Highlight {
    Command,
    Mention,
    Image(u32),
    Keyword(Color),
    Ghost,
}

pub struct Highlighter {
    phase: u8,
    ghost: Option<(usize, usize, usize)>,
    line: usize,
}

impl highlighter::Highlighter for Highlighter {
    type Settings = Settings;
    type Highlight = Highlight;
    type Iterator<'a> = std::vec::IntoIter<(Range<usize>, Highlight)>;

    fn new(settings: &Settings) -> Self {
        Self { phase: settings.phase, ghost: settings.ghost, line: 0 }
    }

    fn update(&mut self, settings: &Settings) {
        if settings.phase != self.phase || settings.ghost != self.ghost {
            self.phase = settings.phase;
            self.ghost = settings.ghost;
            self.line = 0;
        }
    }

    fn change_line(&mut self, line: usize) {
        self.line = self.line.min(line);
    }

    fn highlight_line(&mut self, line: &str) -> Self::Iterator<'_> {
        let ghost = self.ghost.filter(|(at, ..)| *at == self.line).map(|(_, start, end)| (start, end));
        let spans = spans(line, self.line == 0, self.phase, ghost);
        self.line += 1;
        spans.into_iter()
    }

    fn current_line(&self) -> usize {
        self.line
    }
}

pub fn format(highlight: &Highlight, theme: &Theme) -> Format<Font> {
    let (t, bold) = (for_theme(theme), Font { weight: font::Weight::Semibold, ..tokens().font(T::Body) });
    match *highlight {
        Highlight::Command => Format { color: Some(t.color(ColorRole::Accent)), font: Some(bold) },
        Highlight::Mention => Format { color: Some(t.color(ColorRole::Mention)), font: None },
        Highlight::Image(n) => Format { color: Some(t.color(ColorRole::chip(n))), font: Some(bold) },
        Highlight::Keyword(color) => Format { color: Some(color), font: Some(bold) },
        Highlight::Ghost => Format { color: Some(t.color(ColorRole::Text2)), font: None },
    }
}

pub fn has_keyword(line: &str) -> bool {
    KEYWORDS.iter().any(|keyword| keyword_ranges(line, keyword.word).next().is_some())
}

fn spans(line: &str, first: bool, phase: u8, ghost: Option<(usize, usize)>) -> Vec<(Range<usize>, Highlight)> {
    let committed = ghost.map_or(line, |(start, _)| &line[..start]);
    let mut spans = Vec::new();
    if first && let Some(rest) = committed.strip_prefix('/') {
        let name = rest.find(|c: char| !(c.is_alphanumeric() || matches!(c, '-' | '_' | '.' | ':'))).unwrap_or(rest.len());
        if name > 0 {
            spans.push((0..1 + name, Highlight::Command));
        }
    }
    spans.extend(mentions(committed).map(|range| (range, Highlight::Mention)));
    spans.extend(image_tokens(committed).map(|(span, n)| (span, Highlight::Image(n))));
    for keyword in &KEYWORDS {
        for range in keyword_ranges(committed, keyword.word) {
            if spans.iter().any(|(taken, _)| taken.start < range.end && range.start < taken.end) {
                continue;
            }
            let chars = keyword.word.chars().count();
            let mut start = range.start;
            for (index, c) in keyword.word.chars().enumerate() {
                let end = start + c.len_utf8();
                spans.push((start..end, Highlight::Keyword(gradient(keyword, index, chars, phase))));
                start = end;
            }
        }
    }
    if let Some((start, end)) = ghost {
        spans.push((start..end, Highlight::Ghost));
    }
    spans.sort_by_key(|(range, _)| range.start);
    spans
}

pub(super) fn mentions(line: &str) -> impl Iterator<Item = Range<usize>> + '_ {
    let mut previous: Option<char> = None;
    line.char_indices().filter_map(move |(at, c)| {
        let starts = c == '@' && previous.is_none_or(char::is_whitespace);
        previous = Some(c);
        if !starts {
            return None;
        }
        let after = &line[at + 1..];
        if let Some(quoted) = after.strip_prefix('"') {
            return quoted.find('"').map(|close| at..at + close + 3);
        }
        let word = &after[..after.find(char::is_whitespace).unwrap_or(after.len())];
        let word = word.trim_end_matches([',', '.', ';', ':', '!', '?', ')', ']', '"', '\'']);
        (!word.is_empty()).then(|| at..at + 1 + word.len())
    })
}

pub(super) fn image_tokens(line: &str) -> impl Iterator<Item = (Range<usize>, u32)> + '_ {
    line.match_indices("[Image #").filter_map(move |(at, prefix)| {
        let rest = &line[at + prefix.len()..];
        let digits = rest.find(|c: char| !c.is_ascii_digit()).unwrap_or(rest.len());
        let n = rest[..digits].parse().ok()?;
        rest[digits..].starts_with(']').then(|| (at..at + prefix.len() + digits + 1, n))
    })
}

fn keyword_ranges<'a>(line: &'a str, word: &'a str) -> impl Iterator<Item = Range<usize>> + 'a {
    let joins = |c: char| c.is_alphanumeric() || c == '_';
    line.match_indices(word).filter_map(move |(at, _)| {
        let before = &line[..at];
        let after = &line[at + word.len()..];
        let prev = before.chars().next_back();
        if prev.is_some_and(|c| joins(c) || matches!(c, '.' | '/' | '\\' | '-')) || before.ends_with("::") {
            return None;
        }
        let mut next = after.chars();
        match next.next() {
            Some(c) if joins(c) || matches!(c, '/' | '\\' | '-' | '(') => None,
            Some('.') if next.next().is_some_and(|c| joins(c) || c == '-') => None,
            _ => Some(at..at + word.len()),
        }
    })
}

fn gradient(keyword: &Keyword, index: usize, chars: usize, phase: u8) -> Color {
    let shift = working::progress(phase);
    let at = (index as f32 / chars as f32 + shift).fract();
    let stop = ((at * STOPS as f32) as usize % STOPS) as f32 / STOPS as f32;
    let hue = (keyword.hue.0 + stop * (keyword.hue.1 - keyword.hue.0)).rem_euclid(360.0);
    let lightness = keyword.lightness.map_or(62.0, |(from, to)| from + stop * (to - from));
    hsl(hue, 0.9, lightness / 100.0)
}

fn hsl(hue: f32, saturation: f32, lightness: f32) -> Color {
    let chroma = (1.0 - (2.0 * lightness - 1.0).abs()) * saturation;
    let sector = hue / 60.0;
    let x = chroma * (1.0 - (sector.rem_euclid(2.0) - 1.0).abs());
    let (r, g, b) = match sector as u32 {
        0 => (chroma, x, 0.0),
        1 => (x, chroma, 0.0),
        2 => (0.0, chroma, x),
        3 => (0.0, x, chroma),
        4 => (x, 0.0, chroma),
        _ => (chroma, 0.0, x),
    };
    let m = lightness - chroma / 2.0;
    omgui_ui_kit::theme::rgb(r + m, g + m, b + m)
}
