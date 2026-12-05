use omgui_ui_core::app::Message;

use super::*;

fn shows(app: &App, text: &str) -> bool {
    iced_test::Simulator::new(view(app)).find(text).is_ok()
}

#[test]
fn dismissing_a_notice_hides_it_and_the_next_notice_still_displays() {
    let mut test = crate::app::tests::TestApp::test("notice");
    test.app.notify("first notice");
    assert!(shows(&test.app, "first notice"));
    test.send(Message::Shell(Msg::DismissNotice));
    assert!(!shows(&test.app, "first notice"));
    test.app.notify("second notice");
    assert!(shows(&test.app, "second notice"));
}

#[test]
fn dismissed_font_notice_stays_hidden_across_identical_refreshes_and_clears_on_change() {
    use omgui_ui_profiles::screens::appearance;
    let mut test = crate::app::tests::TestApp::test("font-notice");
    let set_font = |name: &str| Message::from(appearance::Msg::Font("font.ui".into(), name.into()));
    test.send(set_font("Missing Layout Font A"));
    let first = test.app.shell.font_notice.clone().expect("missing family is reported");
    assert!(shows(&test.app, &first));

    test.send(Message::Shell(Msg::DismissFontNotice));
    test.app.shell.refresh_theme();
    assert!(!shows(&test.app, &first));

    test.send(set_font("Missing Layout Font B"));
    let second = test.app.shell.font_notice.as_deref().expect("a different missing family is reported");
    assert!(second.contains("Missing Layout Font B"));
    assert!(shows(&test.app, second));
}

#[test]
fn sidebar_new_session_label_fits_beside_its_shortcut() {
    use iced_test::selector::Candidate;

    const TITLE: &str = "New session"; // lint:allow
    let mut test = crate::app::tests::TestApp::test("omp");
    test.session("hi");
    let keymap = &test.app.shell.keymap;
    let shortcut = keymap.chord_for(&omgui_ui_core::shell::palette::CommandId::from_static("session.new")).unwrap().label(keymap.platform());
    for width in [640.0, 480.0] {
        let mut ui = iced_test::Simulator::with_size(iced::Settings::default(), iced::Size::new(width, 480.0), view(&test.app));
        let title = ui.find(|candidate: Candidate<'_>| match candidate {
            Candidate::Text { bounds, content, .. }
                if content == TITLE || content.strip_suffix('…').is_some_and(|prefix| !prefix.is_empty() && TITLE.starts_with(prefix)) => Some(bounds),
            _ => None,
        }).expect("the full or ellipsized sidebar title");
        assert!(title.height <= ts(T::Body) * tokens().line_height, "the sidebar label must fit on one line at {width}px: {title:?}");
        if let Ok(hint) = ui.find(shortcut.as_str()) {
            assert!(title.x + title.width <= hint.bounds().x, "the sidebar label must not overlap its shortcut at {width}px");
        }
    }
}
