// The app's assets, embedded from teams/ui_kit/assets so the program needs no files beside it.
// The table is sorted by name for the binary search. Add a file here when that folder gets one;
// assets_tests.blood compares the table with the folder.
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef struct Asset { const char *name; const uint8_t *data; size_t len; } Asset;

static const uint8_t a0[] = {
#embed "../assets/emoji/emoji-en.tsv"
};
static const uint8_t a1[] = {
#embed "../assets/emoji/emoji.tsv"
};
static const uint8_t a2[] = {
#embed "../assets/emoticons.tsv"
};
static const uint8_t a3[] = {
#embed "../assets/fluent-emoji/1f38c.png"
};
static const uint8_t a4[] = {
#embed "../assets/fluent-emoji/1f3c1.png"
};
static const uint8_t a5[] = {
#embed "../assets/fluent-emoji/1f3c3-200d-2640-200d-27a1.png"
};
static const uint8_t a6[] = {
#embed "../assets/fluent-emoji/1f3c3-200d-2642-200d-27a1.png"
};
static const uint8_t a7[] = {
#embed "../assets/fluent-emoji/1f3e9.png"
};
static const uint8_t a8[] = {
#embed "../assets/fluent-emoji/1f3f3-200d-1f308.png"
};
static const uint8_t a9[] = {
#embed "../assets/fluent-emoji/1f3f3-200d-26a7.png"
};
static const uint8_t a10[] = {
#embed "../assets/fluent-emoji/1f3f3.png"
};
static const uint8_t a11[] = {
#embed "../assets/fluent-emoji/1f3f4-200d-2620.png"
};
static const uint8_t a12[] = {
#embed "../assets/fluent-emoji/1f3f4.png"
};
static const uint8_t a13[] = {
#embed "../assets/fluent-emoji/1f431.png"
};
static const uint8_t a14[] = {
#embed "../assets/fluent-emoji/1f468-200d-1f9af-200d-27a1.png"
};
static const uint8_t a15[] = {
#embed "../assets/fluent-emoji/1f468-200d-1f9bc-200d-27a1.png"
};
static const uint8_t a16[] = {
#embed "../assets/fluent-emoji/1f468-200d-1f9bd-200d-27a1.png"
};
static const uint8_t a17[] = {
#embed "../assets/fluent-emoji/1f469-200d-1f37c.png"
};
static const uint8_t a18[] = {
#embed "../assets/fluent-emoji/1f469-200d-1f9af-200d-27a1.png"
};
static const uint8_t a19[] = {
#embed "../assets/fluent-emoji/1f469-200d-1f9bc-200d-27a1.png"
};
static const uint8_t a20[] = {
#embed "../assets/fluent-emoji/1f469-200d-1f9bd-200d-27a1.png"
};
static const uint8_t a21[] = {
#embed "../assets/fluent-emoji/1f46f-200d-2640.png"
};
static const uint8_t a22[] = {
#embed "../assets/fluent-emoji/1f46f-200d-2642.png"
};
static const uint8_t a23[] = {
#embed "../assets/fluent-emoji/1f46f.png"
};
static const uint8_t a24[] = {
#embed "../assets/fluent-emoji/1f595.png"
};
static const uint8_t a25[] = {
#embed "../assets/fluent-emoji/1f600.png"
};
static const uint8_t a26[] = {
#embed "../assets/fluent-emoji/1f61f.png"
};
static const uint8_t a27[] = {
#embed "../assets/fluent-emoji/1f623.png"
};
static const uint8_t a28[] = {
#embed "../assets/fluent-emoji/1f633.png"
};
static const uint8_t a29[] = {
#embed "../assets/fluent-emoji/1f638.png"
};
static const uint8_t a30[] = {
#embed "../assets/fluent-emoji/1f6a9.png"
};
static const uint8_t a31[] = {
#embed "../assets/fluent-emoji/1f6b5.png"
};
static const uint8_t a32[] = {
#embed "../assets/fluent-emoji/1f6b6-200d-2640-200d-27a1.png"
};
static const uint8_t a33[] = {
#embed "../assets/fluent-emoji/1f6b6-200d-2642-200d-27a1.png"
};
static const uint8_t a34[] = {
#embed "../assets/fluent-emoji/1f6b6.png"
};
static const uint8_t a35[] = {
#embed "../assets/fluent-emoji/1f93c-200d-2640.png"
};
static const uint8_t a36[] = {
#embed "../assets/fluent-emoji/1f93c-200d-2642.png"
};
static const uint8_t a37[] = {
#embed "../assets/fluent-emoji/1f93c.png"
};
static const uint8_t a38[] = {
#embed "../assets/fluent-emoji/1f93d.png"
};
static const uint8_t a39[] = {
#embed "../assets/fluent-emoji/1f93e.png"
};
static const uint8_t a40[] = {
#embed "../assets/fluent-emoji/1f974.png"
};
static const uint8_t a41[] = {
#embed "../assets/fluent-emoji/1f9ce-200d-2640-200d-27a1.png"
};
static const uint8_t a42[] = {
#embed "../assets/fluent-emoji/1f9ce-200d-2642-200d-27a1.png"
};
static const uint8_t a43[] = {
#embed "../assets/fluent-emoji/1f9ce.png"
};
static const uint8_t a44[] = {
#embed "../assets/fluent-emoji/1f9d1-200d-1f9af-200d-27a1.png"
};
static const uint8_t a45[] = {
#embed "../assets/fluent-emoji/1f9d1-200d-1f9bc.png"
};
static const uint8_t a46[] = {
#embed "../assets/fluent-emoji/1f9d1-200d-1f9bd.png"
};
static const uint8_t a47[] = {
#embed "../assets/fluent-emoji/1f9d9.png"
};
static const uint8_t a48[] = {
#embed "../assets/fluent-emoji/1f9f7.png"
};
static const uint8_t a49[] = {
#embed "../assets/fluent-emoji/23f3.png"
};
static const uint8_t a50[] = {
#embed "../assets/fonts/GoogleSansFlex-Bold.ttf"
};
static const uint8_t a51[] = {
#embed "../assets/fonts/GoogleSansFlex-Italic.ttf"
};
static const uint8_t a52[] = {
#embed "../assets/fonts/GoogleSansFlex-Regular.ttf"
};
static const uint8_t a53[] = {
#embed "../assets/fonts/GoogleSansFlex-SemiBold.ttf"
};
static const uint8_t a54[] = {
#embed "../assets/stickers.tsv"
};
static const uint8_t a55[] = {
#embed "../assets/symbols/account_circle.svg"
};
static const uint8_t a56[] = {
#embed "../assets/symbols/add.svg"
};
static const uint8_t a57[] = {
#embed "../assets/symbols/alarm.svg"
};
static const uint8_t a58[] = {
#embed "../assets/symbols/alternate_email.svg"
};
static const uint8_t a59[] = {
#embed "../assets/symbols/apartment.svg"
};
static const uint8_t a60[] = {
#embed "../assets/symbols/arrow_back.svg"
};
static const uint8_t a61[] = {
#embed "../assets/symbols/arrow_downward.svg"
};
static const uint8_t a62[] = {
#embed "../assets/symbols/arrow_forward.svg"
};
static const uint8_t a63[] = {
#embed "../assets/symbols/arrow_upward.svg"
};
static const uint8_t a64[] = {
#embed "../assets/symbols/assignment_turned_in.svg"
};
static const uint8_t a65[] = {
#embed "../assets/symbols/asterisk.svg"
};
static const uint8_t a66[] = {
#embed "../assets/symbols/attach_file.svg"
};
static const uint8_t a67[] = {
#embed "../assets/symbols/attach_money.svg"
};
static const uint8_t a68[] = {
#embed "../assets/symbols/auto_fix_high.svg"
};
static const uint8_t a69[] = {
#embed "../assets/symbols/back_hand.svg"
};
static const uint8_t a70[] = {
#embed "../assets/symbols/backspace.svg"
};
static const uint8_t a71[] = {
#embed "../assets/symbols/bar_chart.svg"
};
static const uint8_t a72[] = {
#embed "../assets/symbols/block.svg"
};
static const uint8_t a73[] = {
#embed "../assets/symbols/bolt.svg"
};
static const uint8_t a74[] = {
#embed "../assets/symbols/bookmark.svg"
};
static const uint8_t a75[] = {
#embed "../assets/symbols/bookmark_remove.svg"
};
static const uint8_t a76[] = {
#embed "../assets/symbols/bot.svg"
};
static const uint8_t a77[] = {
#embed "../assets/symbols/bottom_panel_open.svg"
};
static const uint8_t a78[] = {
#embed "../assets/symbols/build.svg"
};
static const uint8_t a79[] = {
#embed "../assets/symbols/calendar_add_on.svg"
};
static const uint8_t a80[] = {
#embed "../assets/symbols/calendar_clock.svg"
};
static const uint8_t a81[] = {
#embed "../assets/symbols/calendar_month.svg"
};
static const uint8_t a82[] = {
#embed "../assets/symbols/calendar_month_fill.svg"
};
static const uint8_t a83[] = {
#embed "../assets/symbols/call.svg"
};
static const uint8_t a84[] = {
#embed "../assets/symbols/call_end.svg"
};
static const uint8_t a85[] = {
#embed "../assets/symbols/call_fill.svg"
};
static const uint8_t a86[] = {
#embed "../assets/symbols/call_missed.svg"
};
static const uint8_t a87[] = {
#embed "../assets/symbols/campaign.svg"
};
static const uint8_t a88[] = {
#embed "../assets/symbols/cancel.svg"
};
static const uint8_t a89[] = {
#embed "../assets/symbols/cancel_presentation.svg"
};
static const uint8_t a90[] = {
#embed "../assets/symbols/chat_bubble.svg"
};
static const uint8_t a91[] = {
#embed "../assets/symbols/chat_bubble_fill.svg"
};
static const uint8_t a92[] = {
#embed "../assets/symbols/check.svg"
};
static const uint8_t a93[] = {
#embed "../assets/symbols/check_circle.svg"
};
static const uint8_t a94[] = {
#embed "../assets/symbols/chevron_left.svg"
};
static const uint8_t a95[] = {
#embed "../assets/symbols/chevron_right.svg"
};
static const uint8_t a96[] = {
#embed "../assets/symbols/close.svg"
};
static const uint8_t a97[] = {
#embed "../assets/symbols/close_fullscreen.svg"
};
static const uint8_t a98[] = {
#embed "../assets/symbols/closed_caption.svg"
};
static const uint8_t a99[] = {
#embed "../assets/symbols/closed_caption_disabled.svg"
};
static const uint8_t a100[] = {
#embed "../assets/symbols/cloud.svg"
};
static const uint8_t a101[] = {
#embed "../assets/symbols/cloud_upload.svg"
};
static const uint8_t a102[] = {
#embed "../assets/symbols/code.svg"
};
static const uint8_t a103[] = {
#embed "../assets/symbols/code_blocks.svg"
};
static const uint8_t a104[] = {
#embed "../assets/symbols/content_copy.svg"
};
static const uint8_t a105[] = {
#embed "../assets/symbols/content_paste.svg"
};
static const uint8_t a106[] = {
#embed "../assets/symbols/copilot_color.svg"
};
static const uint8_t a107[] = {
#embed "../assets/symbols/crop_free.svg"
};
static const uint8_t a108[] = {
#embed "../assets/symbols/crop_square.svg"
};
static const uint8_t a109[] = {
#embed "../assets/symbols/database.svg"
};
static const uint8_t a110[] = {
#embed "../assets/symbols/delete.svg"
};
static const uint8_t a111[] = {
#embed "../assets/symbols/description.svg"
};
static const uint8_t a112[] = {
#embed "../assets/symbols/desktop_windows.svg"
};
static const uint8_t a113[] = {
#embed "../assets/symbols/domain.svg"
};
static const uint8_t a114[] = {
#embed "../assets/symbols/done.svg"
};
static const uint8_t a115[] = {
#embed "../assets/symbols/done_all.svg"
};
static const uint8_t a116[] = {
#embed "../assets/symbols/download.svg"
};
static const uint8_t a117[] = {
#embed "../assets/symbols/draft.svg"
};
static const uint8_t a118[] = {
#embed "../assets/symbols/drafts.svg"
};
static const uint8_t a119[] = {
#embed "../assets/symbols/edit.svg"
};
static const uint8_t a120[] = {
#embed "../assets/symbols/edit_note.svg"
};
static const uint8_t a121[] = {
#embed "../assets/symbols/error.svg"
};
static const uint8_t a122[] = {
#embed "../assets/symbols/event.svg"
};
static const uint8_t a123[] = {
#embed "../assets/symbols/eyeglasses.svg"
};
static const uint8_t a124[] = {
#embed "../assets/symbols/favorite.svg"
};
static const uint8_t a125[] = {
#embed "../assets/symbols/filter_alt.svg"
};
static const uint8_t a126[] = {
#embed "../assets/symbols/filter_none.svg"
};
static const uint8_t a127[] = {
#embed "../assets/symbols/find_replace.svg"
};
static const uint8_t a128[] = {
#embed "../assets/symbols/flag.svg"
};
static const uint8_t a129[] = {
#embed "../assets/symbols/folder.svg"
};
static const uint8_t a130[] = {
#embed "../assets/symbols/folder_delete.svg"
};
static const uint8_t a131[] = {
#embed "../assets/symbols/folder_open.svg"
};
static const uint8_t a132[] = {
#embed "../assets/symbols/format_clear.svg"
};
static const uint8_t a133[] = {
#embed "../assets/symbols/format_color_text.svg"
};
static const uint8_t a134[] = {
#embed "../assets/symbols/format_h1.svg"
};
static const uint8_t a135[] = {
#embed "../assets/symbols/format_indent_decrease.svg"
};
static const uint8_t a136[] = {
#embed "../assets/symbols/format_indent_increase.svg"
};
static const uint8_t a137[] = {
#embed "../assets/symbols/format_ink_highlighter.svg"
};
static const uint8_t a138[] = {
#embed "../assets/symbols/format_list_bulleted.svg"
};
static const uint8_t a139[] = {
#embed "../assets/symbols/format_list_numbered.svg"
};
static const uint8_t a140[] = {
#embed "../assets/symbols/format_quote.svg"
};
static const uint8_t a141[] = {
#embed "../assets/symbols/format_size.svg"
};
static const uint8_t a142[] = {
#embed "../assets/symbols/forward.svg"
};
static const uint8_t a143[] = {
#embed "../assets/symbols/fullscreen.svg"
};
static const uint8_t a144[] = {
#embed "../assets/symbols/grid_off.svg"
};
static const uint8_t a145[] = {
#embed "../assets/symbols/grid_view.svg"
};
static const uint8_t a146[] = {
#embed "../assets/symbols/group.svg"
};
static const uint8_t a147[] = {
#embed "../assets/symbols/group_fill.svg"
};
static const uint8_t a148[] = {
#embed "../assets/symbols/headphones.svg"
};
static const uint8_t a149[] = {
#embed "../assets/symbols/help.svg"
};
static const uint8_t a150[] = {
#embed "../assets/symbols/home.svg"
};
static const uint8_t a151[] = {
#embed "../assets/symbols/horizontal_rule.svg"
};
static const uint8_t a152[] = {
#embed "../assets/symbols/image.svg"
};
static const uint8_t a153[] = {
#embed "../assets/symbols/inbox.svg"
};
static const uint8_t a154[] = {
#embed "../assets/symbols/info.svg"
};
static const uint8_t a155[] = {
#embed "../assets/symbols/ios_share.svg"
};
static const uint8_t a156[] = {
#embed "../assets/symbols/keep.svg"
};
static const uint8_t a157[] = {
#embed "../assets/symbols/keep_off.svg"
};
static const uint8_t a158[] = {
#embed "../assets/symbols/key.svg"
};
static const uint8_t a159[] = {
#embed "../assets/symbols/keyboard_arrow_down.svg"
};
static const uint8_t a160[] = {
#embed "../assets/symbols/keyboard_arrow_left.svg"
};
static const uint8_t a161[] = {
#embed "../assets/symbols/keyboard_arrow_right.svg"
};
static const uint8_t a162[] = {
#embed "../assets/symbols/keyboard_arrow_up.svg"
};
static const uint8_t a163[] = {
#embed "../assets/symbols/keyboard_return.svg"
};
static const uint8_t a164[] = {
#embed "../assets/symbols/language.svg"
};
static const uint8_t a165[] = {
#embed "../assets/symbols/left_panel_close.svg"
};
static const uint8_t a166[] = {
#embed "../assets/symbols/left_panel_open.svg"
};
static const uint8_t a167[] = {
#embed "../assets/symbols/link.svg"
};
static const uint8_t a168[] = {
#embed "../assets/symbols/list.svg"
};
static const uint8_t a169[] = {
#embed "../assets/symbols/location_on.svg"
};
static const uint8_t a170[] = {
#embed "../assets/symbols/lock.svg"
};
static const uint8_t a171[] = {
#embed "../assets/symbols/lock_open.svg"
};
static const uint8_t a172[] = {
#embed "../assets/symbols/logout.svg"
};
static const uint8_t a173[] = {
#embed "../assets/symbols/mail.svg"
};
static const uint8_t a174[] = {
#embed "../assets/symbols/match_case.svg"
};
static const uint8_t a175[] = {
#embed "../assets/symbols/meeting_live.svg"
};
static const uint8_t a176[] = {
#embed "../assets/symbols/menu_book.svg"
};
static const uint8_t a177[] = {
#embed "../assets/symbols/mic.svg"
};
static const uint8_t a178[] = {
#embed "../assets/symbols/mic_off.svg"
};
static const uint8_t a179[] = {
#embed "../assets/symbols/minimize.svg"
};
static const uint8_t a180[] = {
#embed "../assets/symbols/mobile.svg"
};
static const uint8_t a181[] = {
#embed "../assets/symbols/mode_comment.svg"
};
static const uint8_t a182[] = {
#embed "../assets/symbols/mood.svg"
};
static const uint8_t a183[] = {
#embed "../assets/symbols/more_horiz.svg"
};
static const uint8_t a184[] = {
#embed "../assets/symbols/notification_important.svg"
};
static const uint8_t a185[] = {
#embed "../assets/symbols/notification_important_fill.svg"
};
static const uint8_t a186[] = {
#embed "../assets/symbols/notifications.svg"
};
static const uint8_t a187[] = {
#embed "../assets/symbols/notifications_active.svg"
};
static const uint8_t a188[] = {
#embed "../assets/symbols/notifications_fill.svg"
};
static const uint8_t a189[] = {
#embed "../assets/symbols/notifications_off.svg"
};
static const uint8_t a190[] = {
#embed "../assets/symbols/open_in_full.svg"
};
static const uint8_t a191[] = {
#embed "../assets/symbols/open_in_new.svg"
};
static const uint8_t a192[] = {
#embed "../assets/symbols/palette.svg"
};
static const uint8_t a193[] = {
#embed "../assets/symbols/pause.svg"
};
static const uint8_t a194[] = {
#embed "../assets/symbols/person.svg"
};
static const uint8_t a195[] = {
#embed "../assets/symbols/person_add.svg"
};
static const uint8_t a196[] = {
#embed "../assets/symbols/photo_camera.svg"
};
static const uint8_t a197[] = {
#embed "../assets/symbols/picture_in_picture_alt.svg"
};
static const uint8_t a198[] = {
#embed "../assets/symbols/play_arrow.svg"
};
static const uint8_t a199[] = {
#embed "../assets/symbols/power.svg"
};
static const uint8_t a200[] = {
#embed "../assets/symbols/present_to_all.svg"
};
static const uint8_t a201[] = {
#embed "../assets/symbols/priority_high.svg"
};
static const uint8_t a202[] = {
#embed "../assets/symbols/progress_activity.svg"
};
static const uint8_t a203[] = {
#embed "../assets/symbols/radio_button_checked.svg"
};
static const uint8_t a204[] = {
#embed "../assets/symbols/recap.svg"
};
static const uint8_t a205[] = {
#embed "../assets/symbols/redeem.svg"
};
static const uint8_t a206[] = {
#embed "../assets/symbols/refresh.svg"
};
static const uint8_t a207[] = {
#embed "../assets/symbols/remove.svg"
};
static const uint8_t a208[] = {
#embed "../assets/symbols/reply.svg"
};
static const uint8_t a209[] = {
#embed "../assets/symbols/right_panel_close.svg"
};
static const uint8_t a210[] = {
#embed "../assets/symbols/right_panel_open.svg"
};
static const uint8_t a211[] = {
#embed "../assets/symbols/rocket_launch.svg"
};
static const uint8_t a212[] = {
#embed "../assets/symbols/rotate_left.svg"
};
static const uint8_t a213[] = {
#embed "../assets/symbols/rotate_right.svg"
};
static const uint8_t a214[] = {
#embed "../assets/symbols/schedule.svg"
};
static const uint8_t a215[] = {
#embed "../assets/symbols/schedule_send.svg"
};
static const uint8_t a216[] = {
#embed "../assets/symbols/search.svg"
};
static const uint8_t a217[] = {
#embed "../assets/symbols/sell.svg"
};
static const uint8_t a218[] = {
#embed "../assets/symbols/send.svg"
};
static const uint8_t a219[] = {
#embed "../assets/symbols/settings.svg"
};
static const uint8_t a220[] = {
#embed "../assets/symbols/share.svg"
};
static const uint8_t a221[] = {
#embed "../assets/symbols/shield.svg"
};
static const uint8_t a222[] = {
#embed "../assets/symbols/smart_toy.svg"
};
static const uint8_t a223[] = {
#embed "../assets/symbols/smart_toy_fill.svg"
};
static const uint8_t a224[] = {
#embed "../assets/symbols/spellcheck.svg"
};
static const uint8_t a225[] = {
#embed "../assets/symbols/spinner_arc.svg"
};
static const uint8_t a226[] = {
#embed "../assets/symbols/spinner_track.svg"
};
static const uint8_t a227[] = {
#embed "../assets/symbols/star.svg"
};
static const uint8_t a228[] = {
#embed "../assets/symbols/star_fill.svg"
};
static const uint8_t a229[] = {
#embed "../assets/symbols/status_available.svg"
};
static const uint8_t a230[] = {
#embed "../assets/symbols/status_away.svg"
};
static const uint8_t a231[] = {
#embed "../assets/symbols/status_dnd.svg"
};
static const uint8_t a232[] = {
#embed "../assets/symbols/status_dot.svg"
};
static const uint8_t a233[] = {
#embed "../assets/symbols/status_offline.svg"
};
static const uint8_t a234[] = {
#embed "../assets/symbols/status_ring.svg"
};
static const uint8_t a235[] = {
#embed "../assets/symbols/stop_circle.svg"
};
static const uint8_t a236[] = {
#embed "../assets/symbols/table.svg"
};
static const uint8_t a237[] = {
#embed "../assets/symbols/table_chart.svg"
};
static const uint8_t a238[] = {
#embed "../assets/symbols/tag.svg"
};
static const uint8_t a239[] = {
#embed "../assets/symbols/target.svg"
};
static const uint8_t a240[] = {
#embed "../assets/symbols/text_format.svg"
};
static const uint8_t a241[] = {
#embed "../assets/symbols/text_format_fill.svg"
};
static const uint8_t a242[] = {
#embed "../assets/symbols/thumb_down.svg"
};
static const uint8_t a243[] = {
#embed "../assets/symbols/thumb_up.svg"
};
static const uint8_t a244[] = {
#embed "../assets/symbols/timer.svg"
};
static const uint8_t a245[] = {
#embed "../assets/symbols/translate.svg"
};
static const uint8_t a246[] = {
#embed "../assets/symbols/trophy.svg"
};
static const uint8_t a247[] = {
#embed "../assets/symbols/tune.svg"
};
static const uint8_t a248[] = {
#embed "../assets/symbols/undo.svg"
};
static const uint8_t a249[] = {
#embed "../assets/symbols/unfold_less.svg"
};
static const uint8_t a250[] = {
#embed "../assets/symbols/unfold_more.svg"
};
static const uint8_t a251[] = {
#embed "../assets/symbols/upload.svg"
};
static const uint8_t a252[] = {
#embed "../assets/symbols/verified_user.svg"
};
static const uint8_t a253[] = {
#embed "../assets/symbols/videocam.svg"
};
static const uint8_t a254[] = {
#embed "../assets/symbols/videocam_off.svg"
};
static const uint8_t a255[] = {
#embed "../assets/symbols/view_list.svg"
};
static const uint8_t a256[] = {
#embed "../assets/symbols/visibility.svg"
};
static const uint8_t a257[] = {
#embed "../assets/symbols/visibility_off.svg"
};
static const uint8_t a258[] = {
#embed "../assets/symbols/volume_off.svg"
};
static const uint8_t a259[] = {
#embed "../assets/symbols/volume_up.svg"
};
static const uint8_t a260[] = {
#embed "../assets/symbols/warning.svg"
};
static const uint8_t a261[] = {
#embed "../assets/symbols/wb_sunny.svg"
};
static const uint8_t a262[] = {
#embed "../assets/symbols/web_asset.svg"
};
static const uint8_t a263[] = {
#embed "../assets/symbols/work.svg"
};
static const uint8_t a264[] = {
#embed "../assets/symbols/zoom_in.svg"
};
static const uint8_t a265[] = {
#embed "../assets/symbols/zoom_out.svg"
};

static const uint8_t a266[] = {
#embed "icon/bloody-teams-256.png"
};
static const Asset k_assets[] = {
    { "emoji/emoji-en.tsv", a0, sizeof(a0) },
    { "emoji/emoji.tsv", a1, sizeof(a1) },
    { "emoticons.tsv", a2, sizeof(a2) },
    { "fluent-emoji/1f38c.png", a3, sizeof(a3) },
    { "fluent-emoji/1f3c1.png", a4, sizeof(a4) },
    { "fluent-emoji/1f3c3-200d-2640-200d-27a1.png", a5, sizeof(a5) },
    { "fluent-emoji/1f3c3-200d-2642-200d-27a1.png", a6, sizeof(a6) },
    { "fluent-emoji/1f3e9.png", a7, sizeof(a7) },
    { "fluent-emoji/1f3f3-200d-1f308.png", a8, sizeof(a8) },
    { "fluent-emoji/1f3f3-200d-26a7.png", a9, sizeof(a9) },
    { "fluent-emoji/1f3f3.png", a10, sizeof(a10) },
    { "fluent-emoji/1f3f4-200d-2620.png", a11, sizeof(a11) },
    { "fluent-emoji/1f3f4.png", a12, sizeof(a12) },
    { "fluent-emoji/1f431.png", a13, sizeof(a13) },
    { "fluent-emoji/1f468-200d-1f9af-200d-27a1.png", a14, sizeof(a14) },
    { "fluent-emoji/1f468-200d-1f9bc-200d-27a1.png", a15, sizeof(a15) },
    { "fluent-emoji/1f468-200d-1f9bd-200d-27a1.png", a16, sizeof(a16) },
    { "fluent-emoji/1f469-200d-1f37c.png", a17, sizeof(a17) },
    { "fluent-emoji/1f469-200d-1f9af-200d-27a1.png", a18, sizeof(a18) },
    { "fluent-emoji/1f469-200d-1f9bc-200d-27a1.png", a19, sizeof(a19) },
    { "fluent-emoji/1f469-200d-1f9bd-200d-27a1.png", a20, sizeof(a20) },
    { "fluent-emoji/1f46f-200d-2640.png", a21, sizeof(a21) },
    { "fluent-emoji/1f46f-200d-2642.png", a22, sizeof(a22) },
    { "fluent-emoji/1f46f.png", a23, sizeof(a23) },
    { "fluent-emoji/1f595.png", a24, sizeof(a24) },
    { "fluent-emoji/1f600.png", a25, sizeof(a25) },
    { "fluent-emoji/1f61f.png", a26, sizeof(a26) },
    { "fluent-emoji/1f623.png", a27, sizeof(a27) },
    { "fluent-emoji/1f633.png", a28, sizeof(a28) },
    { "fluent-emoji/1f638.png", a29, sizeof(a29) },
    { "fluent-emoji/1f6a9.png", a30, sizeof(a30) },
    { "fluent-emoji/1f6b5.png", a31, sizeof(a31) },
    { "fluent-emoji/1f6b6-200d-2640-200d-27a1.png", a32, sizeof(a32) },
    { "fluent-emoji/1f6b6-200d-2642-200d-27a1.png", a33, sizeof(a33) },
    { "fluent-emoji/1f6b6.png", a34, sizeof(a34) },
    { "fluent-emoji/1f93c-200d-2640.png", a35, sizeof(a35) },
    { "fluent-emoji/1f93c-200d-2642.png", a36, sizeof(a36) },
    { "fluent-emoji/1f93c.png", a37, sizeof(a37) },
    { "fluent-emoji/1f93d.png", a38, sizeof(a38) },
    { "fluent-emoji/1f93e.png", a39, sizeof(a39) },
    { "fluent-emoji/1f974.png", a40, sizeof(a40) },
    { "fluent-emoji/1f9ce-200d-2640-200d-27a1.png", a41, sizeof(a41) },
    { "fluent-emoji/1f9ce-200d-2642-200d-27a1.png", a42, sizeof(a42) },
    { "fluent-emoji/1f9ce.png", a43, sizeof(a43) },
    { "fluent-emoji/1f9d1-200d-1f9af-200d-27a1.png", a44, sizeof(a44) },
    { "fluent-emoji/1f9d1-200d-1f9bc.png", a45, sizeof(a45) },
    { "fluent-emoji/1f9d1-200d-1f9bd.png", a46, sizeof(a46) },
    { "fluent-emoji/1f9d9.png", a47, sizeof(a47) },
    { "fluent-emoji/1f9f7.png", a48, sizeof(a48) },
    { "fluent-emoji/23f3.png", a49, sizeof(a49) },
    { "fonts/GoogleSansFlex-Bold.ttf", a50, sizeof(a50) },
    { "fonts/GoogleSansFlex-Italic.ttf", a51, sizeof(a51) },
    { "fonts/GoogleSansFlex-Regular.ttf", a52, sizeof(a52) },
    { "fonts/GoogleSansFlex-SemiBold.ttf", a53, sizeof(a53) },
    { "icon/bloody-teams-256.png", a266, sizeof(a266) },
    { "stickers.tsv", a54, sizeof(a54) },
    { "symbols/account_circle.svg", a55, sizeof(a55) },
    { "symbols/add.svg", a56, sizeof(a56) },
    { "symbols/alarm.svg", a57, sizeof(a57) },
    { "symbols/alternate_email.svg", a58, sizeof(a58) },
    { "symbols/apartment.svg", a59, sizeof(a59) },
    { "symbols/arrow_back.svg", a60, sizeof(a60) },
    { "symbols/arrow_downward.svg", a61, sizeof(a61) },
    { "symbols/arrow_forward.svg", a62, sizeof(a62) },
    { "symbols/arrow_upward.svg", a63, sizeof(a63) },
    { "symbols/assignment_turned_in.svg", a64, sizeof(a64) },
    { "symbols/asterisk.svg", a65, sizeof(a65) },
    { "symbols/attach_file.svg", a66, sizeof(a66) },
    { "symbols/attach_money.svg", a67, sizeof(a67) },
    { "symbols/auto_fix_high.svg", a68, sizeof(a68) },
    { "symbols/back_hand.svg", a69, sizeof(a69) },
    { "symbols/backspace.svg", a70, sizeof(a70) },
    { "symbols/bar_chart.svg", a71, sizeof(a71) },
    { "symbols/block.svg", a72, sizeof(a72) },
    { "symbols/bolt.svg", a73, sizeof(a73) },
    { "symbols/bookmark.svg", a74, sizeof(a74) },
    { "symbols/bookmark_remove.svg", a75, sizeof(a75) },
    { "symbols/bot.svg", a76, sizeof(a76) },
    { "symbols/bottom_panel_open.svg", a77, sizeof(a77) },
    { "symbols/build.svg", a78, sizeof(a78) },
    { "symbols/calendar_add_on.svg", a79, sizeof(a79) },
    { "symbols/calendar_clock.svg", a80, sizeof(a80) },
    { "symbols/calendar_month.svg", a81, sizeof(a81) },
    { "symbols/calendar_month_fill.svg", a82, sizeof(a82) },
    { "symbols/call.svg", a83, sizeof(a83) },
    { "symbols/call_end.svg", a84, sizeof(a84) },
    { "symbols/call_fill.svg", a85, sizeof(a85) },
    { "symbols/call_missed.svg", a86, sizeof(a86) },
    { "symbols/campaign.svg", a87, sizeof(a87) },
    { "symbols/cancel.svg", a88, sizeof(a88) },
    { "symbols/cancel_presentation.svg", a89, sizeof(a89) },
    { "symbols/chat_bubble.svg", a90, sizeof(a90) },
    { "symbols/chat_bubble_fill.svg", a91, sizeof(a91) },
    { "symbols/check.svg", a92, sizeof(a92) },
    { "symbols/check_circle.svg", a93, sizeof(a93) },
    { "symbols/chevron_left.svg", a94, sizeof(a94) },
    { "symbols/chevron_right.svg", a95, sizeof(a95) },
    { "symbols/close.svg", a96, sizeof(a96) },
    { "symbols/close_fullscreen.svg", a97, sizeof(a97) },
    { "symbols/closed_caption.svg", a98, sizeof(a98) },
    { "symbols/closed_caption_disabled.svg", a99, sizeof(a99) },
    { "symbols/cloud.svg", a100, sizeof(a100) },
    { "symbols/cloud_upload.svg", a101, sizeof(a101) },
    { "symbols/code.svg", a102, sizeof(a102) },
    { "symbols/code_blocks.svg", a103, sizeof(a103) },
    { "symbols/content_copy.svg", a104, sizeof(a104) },
    { "symbols/content_paste.svg", a105, sizeof(a105) },
    { "symbols/copilot_color.svg", a106, sizeof(a106) },
    { "symbols/crop_free.svg", a107, sizeof(a107) },
    { "symbols/crop_square.svg", a108, sizeof(a108) },
    { "symbols/database.svg", a109, sizeof(a109) },
    { "symbols/delete.svg", a110, sizeof(a110) },
    { "symbols/description.svg", a111, sizeof(a111) },
    { "symbols/desktop_windows.svg", a112, sizeof(a112) },
    { "symbols/domain.svg", a113, sizeof(a113) },
    { "symbols/done.svg", a114, sizeof(a114) },
    { "symbols/done_all.svg", a115, sizeof(a115) },
    { "symbols/download.svg", a116, sizeof(a116) },
    { "symbols/draft.svg", a117, sizeof(a117) },
    { "symbols/drafts.svg", a118, sizeof(a118) },
    { "symbols/edit.svg", a119, sizeof(a119) },
    { "symbols/edit_note.svg", a120, sizeof(a120) },
    { "symbols/error.svg", a121, sizeof(a121) },
    { "symbols/event.svg", a122, sizeof(a122) },
    { "symbols/eyeglasses.svg", a123, sizeof(a123) },
    { "symbols/favorite.svg", a124, sizeof(a124) },
    { "symbols/filter_alt.svg", a125, sizeof(a125) },
    { "symbols/filter_none.svg", a126, sizeof(a126) },
    { "symbols/find_replace.svg", a127, sizeof(a127) },
    { "symbols/flag.svg", a128, sizeof(a128) },
    { "symbols/folder.svg", a129, sizeof(a129) },
    { "symbols/folder_delete.svg", a130, sizeof(a130) },
    { "symbols/folder_open.svg", a131, sizeof(a131) },
    { "symbols/format_clear.svg", a132, sizeof(a132) },
    { "symbols/format_color_text.svg", a133, sizeof(a133) },
    { "symbols/format_h1.svg", a134, sizeof(a134) },
    { "symbols/format_indent_decrease.svg", a135, sizeof(a135) },
    { "symbols/format_indent_increase.svg", a136, sizeof(a136) },
    { "symbols/format_ink_highlighter.svg", a137, sizeof(a137) },
    { "symbols/format_list_bulleted.svg", a138, sizeof(a138) },
    { "symbols/format_list_numbered.svg", a139, sizeof(a139) },
    { "symbols/format_quote.svg", a140, sizeof(a140) },
    { "symbols/format_size.svg", a141, sizeof(a141) },
    { "symbols/forward.svg", a142, sizeof(a142) },
    { "symbols/fullscreen.svg", a143, sizeof(a143) },
    { "symbols/grid_off.svg", a144, sizeof(a144) },
    { "symbols/grid_view.svg", a145, sizeof(a145) },
    { "symbols/group.svg", a146, sizeof(a146) },
    { "symbols/group_fill.svg", a147, sizeof(a147) },
    { "symbols/headphones.svg", a148, sizeof(a148) },
    { "symbols/help.svg", a149, sizeof(a149) },
    { "symbols/home.svg", a150, sizeof(a150) },
    { "symbols/horizontal_rule.svg", a151, sizeof(a151) },
    { "symbols/image.svg", a152, sizeof(a152) },
    { "symbols/inbox.svg", a153, sizeof(a153) },
    { "symbols/info.svg", a154, sizeof(a154) },
    { "symbols/ios_share.svg", a155, sizeof(a155) },
    { "symbols/keep.svg", a156, sizeof(a156) },
    { "symbols/keep_off.svg", a157, sizeof(a157) },
    { "symbols/key.svg", a158, sizeof(a158) },
    { "symbols/keyboard_arrow_down.svg", a159, sizeof(a159) },
    { "symbols/keyboard_arrow_left.svg", a160, sizeof(a160) },
    { "symbols/keyboard_arrow_right.svg", a161, sizeof(a161) },
    { "symbols/keyboard_arrow_up.svg", a162, sizeof(a162) },
    { "symbols/keyboard_return.svg", a163, sizeof(a163) },
    { "symbols/language.svg", a164, sizeof(a164) },
    { "symbols/left_panel_close.svg", a165, sizeof(a165) },
    { "symbols/left_panel_open.svg", a166, sizeof(a166) },
    { "symbols/link.svg", a167, sizeof(a167) },
    { "symbols/list.svg", a168, sizeof(a168) },
    { "symbols/location_on.svg", a169, sizeof(a169) },
    { "symbols/lock.svg", a170, sizeof(a170) },
    { "symbols/lock_open.svg", a171, sizeof(a171) },
    { "symbols/logout.svg", a172, sizeof(a172) },
    { "symbols/mail.svg", a173, sizeof(a173) },
    { "symbols/match_case.svg", a174, sizeof(a174) },
    { "symbols/meeting_live.svg", a175, sizeof(a175) },
    { "symbols/menu_book.svg", a176, sizeof(a176) },
    { "symbols/mic.svg", a177, sizeof(a177) },
    { "symbols/mic_off.svg", a178, sizeof(a178) },
    { "symbols/minimize.svg", a179, sizeof(a179) },
    { "symbols/mobile.svg", a180, sizeof(a180) },
    { "symbols/mode_comment.svg", a181, sizeof(a181) },
    { "symbols/mood.svg", a182, sizeof(a182) },
    { "symbols/more_horiz.svg", a183, sizeof(a183) },
    { "symbols/notification_important.svg", a184, sizeof(a184) },
    { "symbols/notification_important_fill.svg", a185, sizeof(a185) },
    { "symbols/notifications.svg", a186, sizeof(a186) },
    { "symbols/notifications_active.svg", a187, sizeof(a187) },
    { "symbols/notifications_fill.svg", a188, sizeof(a188) },
    { "symbols/notifications_off.svg", a189, sizeof(a189) },
    { "symbols/open_in_full.svg", a190, sizeof(a190) },
    { "symbols/open_in_new.svg", a191, sizeof(a191) },
    { "symbols/palette.svg", a192, sizeof(a192) },
    { "symbols/pause.svg", a193, sizeof(a193) },
    { "symbols/person.svg", a194, sizeof(a194) },
    { "symbols/person_add.svg", a195, sizeof(a195) },
    { "symbols/photo_camera.svg", a196, sizeof(a196) },
    { "symbols/picture_in_picture_alt.svg", a197, sizeof(a197) },
    { "symbols/play_arrow.svg", a198, sizeof(a198) },
    { "symbols/power.svg", a199, sizeof(a199) },
    { "symbols/present_to_all.svg", a200, sizeof(a200) },
    { "symbols/priority_high.svg", a201, sizeof(a201) },
    { "symbols/progress_activity.svg", a202, sizeof(a202) },
    { "symbols/radio_button_checked.svg", a203, sizeof(a203) },
    { "symbols/recap.svg", a204, sizeof(a204) },
    { "symbols/redeem.svg", a205, sizeof(a205) },
    { "symbols/refresh.svg", a206, sizeof(a206) },
    { "symbols/remove.svg", a207, sizeof(a207) },
    { "symbols/reply.svg", a208, sizeof(a208) },
    { "symbols/right_panel_close.svg", a209, sizeof(a209) },
    { "symbols/right_panel_open.svg", a210, sizeof(a210) },
    { "symbols/rocket_launch.svg", a211, sizeof(a211) },
    { "symbols/rotate_left.svg", a212, sizeof(a212) },
    { "symbols/rotate_right.svg", a213, sizeof(a213) },
    { "symbols/schedule.svg", a214, sizeof(a214) },
    { "symbols/schedule_send.svg", a215, sizeof(a215) },
    { "symbols/search.svg", a216, sizeof(a216) },
    { "symbols/sell.svg", a217, sizeof(a217) },
    { "symbols/send.svg", a218, sizeof(a218) },
    { "symbols/settings.svg", a219, sizeof(a219) },
    { "symbols/share.svg", a220, sizeof(a220) },
    { "symbols/shield.svg", a221, sizeof(a221) },
    { "symbols/smart_toy.svg", a222, sizeof(a222) },
    { "symbols/smart_toy_fill.svg", a223, sizeof(a223) },
    { "symbols/spellcheck.svg", a224, sizeof(a224) },
    { "symbols/spinner_arc.svg", a225, sizeof(a225) },
    { "symbols/spinner_track.svg", a226, sizeof(a226) },
    { "symbols/star.svg", a227, sizeof(a227) },
    { "symbols/star_fill.svg", a228, sizeof(a228) },
    { "symbols/status_available.svg", a229, sizeof(a229) },
    { "symbols/status_away.svg", a230, sizeof(a230) },
    { "symbols/status_dnd.svg", a231, sizeof(a231) },
    { "symbols/status_dot.svg", a232, sizeof(a232) },
    { "symbols/status_offline.svg", a233, sizeof(a233) },
    { "symbols/status_ring.svg", a234, sizeof(a234) },
    { "symbols/stop_circle.svg", a235, sizeof(a235) },
    { "symbols/table.svg", a236, sizeof(a236) },
    { "symbols/table_chart.svg", a237, sizeof(a237) },
    { "symbols/tag.svg", a238, sizeof(a238) },
    { "symbols/target.svg", a239, sizeof(a239) },
    { "symbols/text_format.svg", a240, sizeof(a240) },
    { "symbols/text_format_fill.svg", a241, sizeof(a241) },
    { "symbols/thumb_down.svg", a242, sizeof(a242) },
    { "symbols/thumb_up.svg", a243, sizeof(a243) },
    { "symbols/timer.svg", a244, sizeof(a244) },
    { "symbols/translate.svg", a245, sizeof(a245) },
    { "symbols/trophy.svg", a246, sizeof(a246) },
    { "symbols/tune.svg", a247, sizeof(a247) },
    { "symbols/undo.svg", a248, sizeof(a248) },
    { "symbols/unfold_less.svg", a249, sizeof(a249) },
    { "symbols/unfold_more.svg", a250, sizeof(a250) },
    { "symbols/upload.svg", a251, sizeof(a251) },
    { "symbols/verified_user.svg", a252, sizeof(a252) },
    { "symbols/videocam.svg", a253, sizeof(a253) },
    { "symbols/videocam_off.svg", a254, sizeof(a254) },
    { "symbols/view_list.svg", a255, sizeof(a255) },
    { "symbols/visibility.svg", a256, sizeof(a256) },
    { "symbols/visibility_off.svg", a257, sizeof(a257) },
    { "symbols/volume_off.svg", a258, sizeof(a258) },
    { "symbols/volume_up.svg", a259, sizeof(a259) },
    { "symbols/warning.svg", a260, sizeof(a260) },
    { "symbols/wb_sunny.svg", a261, sizeof(a261) },
    { "symbols/web_asset.svg", a262, sizeof(a262) },
    { "symbols/work.svg", a263, sizeof(a263) },
    { "symbols/zoom_in.svg", a264, sizeof(a264) },
    { "symbols/zoom_out.svg", a265, sizeof(a265) },
};
#define ASSET_N (sizeof(k_assets) / sizeof(k_assets[0]))

// The length of asset `name`, or 0. Copies it to `out` when it fits.
uint64_t rt_ui_kit_asset(const uint8_t *name, size_t name_len, uint8_t *out, size_t out_cap) {
    size_t lo = 0, hi = ASSET_N;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        const Asset *a = &k_assets[mid];
        size_t len = strlen(a->name);
        int c = memcmp(name, a->name, name_len < len ? name_len : len);
        if (c == 0) c = (name_len > len) - (name_len < len);
        if (c == 0) {
            if (out && out_cap >= a->len) memcpy(out, a->data, a->len);
            return a->len;
        }
        if (c < 0) hi = mid; else lo = mid + 1;
    }
    return 0;
}

uint64_t rt_ui_kit_asset_count(void) { return ASSET_N; }

// Copies the name of asset `ix` and returns its length, or 0 past the end.
uint64_t rt_ui_kit_asset_name(uint64_t ix, uint8_t *out, size_t out_cap) {
    if (ix >= ASSET_N) return 0;
    size_t len = strlen(k_assets[ix].name);
    if (out && out_cap >= len) memcpy(out, k_assets[ix].name, len);
    return len;
}
