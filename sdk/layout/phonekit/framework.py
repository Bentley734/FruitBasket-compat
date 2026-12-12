"""The framework: the app-independent edits of three game UI files, built once into the host (phoned, files.h).

  phone_launcher   + flow state 'app_custom' (hosts the dev app's flow, whose screen the host swaps per app) and the
                   link 'to_app_custom' on the home view
  homescreen_main  + a name label for the focused custom app (text 3 of the shared models, set by the host), shown while
                   a custom app's grid entry has focus (int 3 == 1); Cross on such an entry follows 'to_app_custom'
                   + the card: under the hint widget, for the one app that asks for it (models PhoneCard/PhoneCardUI);
                   Cross on it, or Triangle while no custom entry has focus (int 3 == 2), opens that app
                   + the grid row sized by its content (a fifth row of icons pushes the name label down)
  app_tile         + the icon palette: a disc with one of GLYPHS, picked by the entry's _cellphoneAppId
                   (custom app ids are 0x1000 + glyph * 0x40 + slot, handed out by the host)

All apps share the two models PhoneApp / PhoneAppUI: the host writes the active app's values into them. The card
has its own two (PhoneCard / PhoneCardUI): the card app's values, whatever has focus."""
import copy, os, struct
from .rbftree import parse, serialize, S, STR, AB
from . import ui
from .ui import rect, image, panel, stack, label, meter, marquee, bind_if, bind_text, bind_meter, bool_link, CENTER, FILL, LP, V
from .picture import POOL
from .edits import Prog
from .game import (joaat, load, original, kid, kids, text, attr, set_text, set_attr, set_bool, set_int, by_id, named, behaviors, beh,
                   drop, insert_before, replace_op, flowop, find, D, F_LAUNCHER, F_HOME, F_TILE, F_SANDBOX, F_SBFLOW)

MODELS = tuple(ui.MODELS)          # ('PhoneApp', 'PhoneAppUI')
CARD_MODELS = ('PhoneCard', 'PhoneCardUI')
CARD_FOCUS = 'PHONE_CARD'          # the card's focus event: CELLPHONE {984750e7, joaat('phone_card')}
# card values (host): ints 0 progress, 1 progress max, 2 the app's glyph + 1 (0 = no card), 3 art + 1 (0 = none)
#                     + CARD_CONTROLS if the app asked for the transport buttons + CARD_PLAYING while bit 0 of its int 2
#                     is set; int 2 also + CARD_HOTKEY while Triangle on the home screen opens the card app
#                     (phone_card_hotkey);
#                     texts 0 title, 1 subtitle, 2 header (the app's name)
CARD_CONTROLS, CARD_PLAYING = 0x200, 0x100   # in int 3
CARD_HOTKEY = 0x100                          # in int 2
CARD_OPEN = 'PHONE_CARD_OPEN'     # Triangle posts it: the host puts the card app's screen in place before the load
# the transport buttons' events: the host sends them to the card app as PH_EV_CARD + 0 (prev), 1 (play/pause), 2 (next)
CARD_EVENTS = ('PHONE_CARD_PREV', 'PHONE_CARD_PLAYPAUSE', 'PHONE_CARD_NEXT')
_CF = [(0, '_widgetHeaderText'), (0, '_widgetSubheaderText'), (1, '_widgetHeaderText'), (1, '_widgetSubheaderText')]
_CT = [(0, '_widgetHeaderRawText'), (0, '_widgetSubheaderRawText'), (1, '_widgetHeaderRawText')]
def CINT(i): m, f = _CF[i]; return '%s.%s' % (CARD_MODELS[m], f)
def CTEXT(i): m, f = _CT[i]; return '%s.%s' % (CARD_MODELS[m], f)
STATE, LINK = 'app_custom', 'to_app_custom'
# pages 1..7: spare game screens, one per page (dev screens, and the 'blocked' / splash screens of the crypto, news,
# vehicle and property apps); the host serves a page for its screen only between its tab's focus and its load
PAGE_SCENES = [None, 'phone/app_sandbox/screens/app_sandbox_another_screen', 'phone/app_texture_display_only/screens/app_texture_display_only_main',
               'phone/app_crypto/screens/app_crypto_blocked', 'phone/app_news/screens/app_news_blocked',
               'phone/app_vehicle_management/screens/app_vehicle_management_blocked', 'phone/app_crypto/screens/app_crypto_splash',
               'phone/app_property_management/screens/app_property_management_splash']
PAGE_LINK, HOME_LINK = ui.PAGE_LINK, ui.HOME_LINK   # pages: to another page / back to page 0 (launcher links)
ID_BASE, ID_STRIDE = 0x1000, 0x40
# app icons: game textures that load in the phone (the first four are verified in game, the rest are the phone's own
# small app icons). Append only: an app's glyph is its index here.
GLYPHS = ['APP_ICON_AI_ASSISTANT_SMALL', 'NOTIFICATION_HEADPHONES', 'audio_play', 'audio_mix_the_vault',
          'APP_ICON_SOCIAL_MEDIA_SMALL', 'APP_ICON_TEXT_MESSENGER_SMALL', 'APP_ICON_PHONE_SMALL', 'APP_ICON_CRYPTO_SMALL',
          'APP_ICON_CAMERA_SMALL', 'APP_ICON_NOTIFICATIONS_SMALL', 'APP_ICON_MAP_SMALL', 'APP_ICON_CONTACTS_SMALL']
NTINT = len(GLYPHS)          # the glyphs above are drawn in the accent color on a dark disc
GLYPHS += [t for t, (w, h, f) in POOL.items() if w == 256]   # icon textures (an app's own icon painted in at runtime,
# picture.py): drawn as they are. Only the 256 x 256 ones: the tile with the 128 x 128 vehicle textures in its palette
# crashed the game while the grid filled (2026-12-08).
ID_MAX = ID_BASE + len(GLYPHS) * ID_STRIDE - 1
ID_TINT_MAX = ID_BASE + NTINT * ID_STRIDE - 1
ACCENT, ICON_BG = 'COLOR_THEME_ACCENT_PRIMARY', 'COLOR_BACKGROUND_XDARK'

def flow_link(key, path):
    """LinkMap item: link `key` -> the flow state at `path` (state IDs, '^' = up one)."""
    from .rbftree import AS
    return S('Item', AS('key', key), S('TargetPath', S('pathElements', *[S('Item', STR(x)) for x in path])))
def loader_state(ident, resources, links, children):
    """A flow state that streams `resources` [(type, name)] in, then follows its 'next' link."""
    from .rbftree import AS
    return S('Item', V('ID', ident),
             ui._typed('State', 'rage__StateResourceLoader', S('Resources', *[ui._typed('Item', ty, V('Name', nm)) for ty, nm in resources])),
             S('LinkMap', *links), S('Children', *children))
HOST = 'MV_Phone.PAN_PhoneContainer.VB_PhoneScaler.PAN_PhoneContent.PAN_PhoneHost'   # where the phone hosts an app's scene
def scene_state(ident, scene, links):
    """A flow state that shows the streamed scene `scene` in the phone."""
    return S('Item', V('ID', ident),
             ui._typed('State', 'StateUIObjectStreamedSceneHost', V('ParentPath', HOST),
                       S('TransitionModule', AB('TryToHideOnSuspended', False)), V('SceneName', scene)),
             S('LinkMap', *links))
SCENE_RES, PREFAB_RES = 'UIObjectSceneStreamingDependencyResource', 'rage__fwuiPrefabStreamingDependencyResource'
SB_MAIN = 'phone/app_sandbox/screens/app_sandbox_main'   # the game's unused dev-app screen: our app screens' slot
SB_ITEM = 'phone/app_sandbox/controls/list_item_labeled_button'

def launcher():
    p = Prog(); home = p.root.by_id('app_homescreen_view'); lm = home.kid('LinkMap'); ch = home.kid('Children')
    lm.append(flow_link(LINK, [STATE]))
    # The app state, in the pattern of the game's payment app (screens opened from a screen are its children; it stays
    # loaded under them; a host of the dev app's own flow lets only exit_app out):
    #   app_custom: loader (list-item prefab, app_sandbox_main) -> main     main: page 0, loaded once per app open
    #   pg_<i> (sibling of main): loader (PAGE_SCENES[i]) -> page_<i>     page i (1..7) has a screen of its own
    # A screen stays cached until the app is left, so each page has its own (a spare game screen: the host serves page
    # i for PAGE_SCENES[i] when page i is about to open) and a cached copy is always the right page. Links: page_link
    # -> PAGE_LINK<i> (to pg_<i>, a sibling of the current page), HOME_LINK -> main, exit_app -> the home screen.
    # (Measured with the load log: a page scene state without a loader above it loads nothing; Cross stalls the flow.
    # A page loader as a child of main loaded and swapped its screen, but the page never showed: Home stayed up.)
    # What didn't work: one shared page screen (came back cached: the old page); pages entered through the home screen
    # (reloaded, but the home screen kept the focus: dead rows); a hosted sandbox flow (only exit_app got out of it).
    # (no AlwaysFocus, as the payment app: on main it kept the hidden Home taking the input under an open page)
    pages = []
    for i in range(1, ui.NPAGES):   # a loader per page (a scene state with no loader above it loads nothing: measured)
        sc = scene_state('page_%d' % i, PAGE_SCENES[i],
                         [flow_link('exit_app', ['^', '^', '^']), flow_link(HOME_LINK, ['^', '^', 'app_sandbox_main'])] +
                         [flow_link('%s%d' % (PAGE_LINK, k), ['^', '^', 'pg_%d' % k]) for k in range(1, ui.NPAGES) if k != i])
        pages.append(loader_state('pg_%d' % i, [(SCENE_RES, PAGE_SCENES[i])], [flow_link('next', ['page_%d' % i])], [sc]))
    m = scene_state('app_sandbox_main', SB_MAIN,
                    [flow_link('exit_app', ['^', '^'])] + [flow_link('%s%d' % (PAGE_LINK, k), ['^', 'pg_%d' % k]) for k in range(1, ui.NPAGES)])
    ns = loader_state(STATE, [(SCENE_RES, SB_MAIN), (PREFAB_RES, SB_ITEM)], [flow_link('next', ['app_sandbox_main'])], [m] + pages)
    ch.append(ns)   # pages are siblings of main: a page replaces Home (as a child it loaded but never showed)
    return p

NAME_H = 64.0     # the home screen's app name pill (the game's is 96 px)
def home():
    p = Prog(); t = p.root; scr = t.kid('UIScreen')
    grid = t.named('GRD_HomeScreenContent')
    rows = grid.kid('SpecializedLayoutParams').kid('rows')
    _card(t, grid, rows)
    # the app list (row 4) fills what the other rows leave: shrink the fixed gaps around it (1: above the card, 5: list
    # -> name, 7 + 8: the name, 9: bottom) so a fifth row of icons fits above the name. (An AUTO row 4 measures the wrap
    # panel as 0.) The fixed rows total 88 px; the name pill (64 px, NAME_H) sits in rows 7 + 8 (8 + 56 px), 16 px above
    # the bottom. (Before: the game's 96 px pill centred in 64 px overflowed the screen's bottom edge by 16 px.)
    for r, px in ((1, 4.0), (5, 4.0), (7, 8.0), (8, 56.0), (9, 16.0)):
        row = rows.kid('Item', r); row.kid('type').check_text('SIZING_TYPE_PIXEL'); row.set_double('size', px)
    # the name labels (the game's and ours) over rows 7 + 8: row 6 stays empty, the app list gets its room
    span = t.named('RECT_HomeScreenBG').kid('DependencyLayoutParams').geta('rowSpan').clone(); span.set_raw(struct.pack('<q', 2))
    def to_bottom(g):
        d = g.kid('DependencyLayoutParams'); d.set_int('row', 7); d.append(span.clone())
        g.kid('SpecializedLayoutParams').kid('rows').kid('Item').set_double('minSize', NAME_H)
    # the game shows no name for an app it doesn't know: a copy of GRD_AppName shows the focused custom app's (text 3)
    nm = t.named('GRD_AppName').clone(); nm.kid('Name').set_text('GRD_CustomAppName')
    tx = nm.named('TXT_AppName'); tx.drop('BindingSet', 'Text', 'RawText')
    tx.insert_before('Style', bind_text(ui.NAME())); tx.insert_before('Style', ui.S('RawText', ui.STR(' ')))
    nm.replace_kid('BindingSet', bind_if('Visible', ui.FOCUS(), 1))
    nm.set_bool('Visible', False)
    grid.kid('Children').append(nm)
    to_bottom(t.named('GRD_AppName')); to_bottom(nm)
    # Cross: two Accept hotkeys that are never enabled together - the game's 'select' (LaunchFocusedApp) unless a custom
    # entry has focus, ours (flow link) while one has. (A selectable in the tile, even disabled, takes Accept away.)
    selk = scr.beh('select'); ours = selk.clone(); ours.kid('Name').set_text('customselect')
    ours.replace_op(flowop(LINK))
    scr.behaviors().insert_after(selk, ours)
    lr = scr.kid('BindingSet').kid('LinkRequests')
    lr.append(bool_link('BehaviorSet.Behaviors.customselect.Enabled', ui.FOCUS(), 1))
    lr.append(bool_link('BehaviorSet.Behaviors.select.Enabled', ui.FOCUS(), 1, op='NOT_EQUAL'))
    # Triangle (the free input 'Toggle', shown in the button bar): opens the card app while the host says so (int 3 == 2)
    hk = scr.beh('suggestions').clone(); hk.kid('Name').set_text('customcard')
    seo = hk.kid('ScriptEventOp').clone(); seo.kid('HashParameter').set_text(CARD_OPEN)
    hk.replace_op(flowop(LINK)); hk.insert_before('FlowOp', seo)   # (as the game's: ScriptEventOp, FlowOp)
    hk.kid('Message').set_text('rage__fwuiInputMessageToggle'); hk.kid('HintText').set_text('SM_VIEW')
    hk.set_atype_all('HintVisible', 0x20)
    scr.behaviors().insert(4, hk)
    # on while the card app wants it (CARD_HOTKEY, whatever has focus: the host switches to the card app's screen on
    # CARD_OPEN); the prompt shows the card app's name: RawHintText, the hotkey's raw-text hint (the camera app binds
    # its prompts the same way); HintText is a text key, a name bound there showed no hint at all
    lr.append(bool_link('BehaviorSet.Behaviors.customcard.Enabled', CINT(2), CARD_HOTKEY, op='GREATER_EQUAL'))
    lr.append(bool_link('BehaviorSet.Behaviors.customcard.HintVisible', CINT(2), CARD_HOTKEY, op='GREATER_EQUAL'))
    nm_link = kids(kid(bind_text(CTEXT(2)), 'LinkRequests'), 'Item')[0]; set_text(kid(kid(nm_link, 'MemberPath'), 'Path'), 'BehaviorSet.Behaviors.customcard.RawHintText')
    lr.append(nm_link)
    # the prompt bar shows one hint per input: Cross's is the enabled one's (the other's hint hidden, not greyed)
    lr.append(bool_link('BehaviorSet.Behaviors.customselect.HintVisible', ui.FOCUS(), 1))
    lr.append(bool_link('BehaviorSet.Behaviors.select.HintVisible', ui.FOCUS(), 1, op='NOT_EQUAL'))
    return p

def _palette(name, w, h, path, tint, flags=()):
    """Panel of GLYPHS images (w x h); the one whose index + 1 equals int `path` shows. flags: values the int may also
    carry added (card flags): the image's alpha then comes from a dictionary of index + 1 + each."""
    ims = []
    for g, tex in enumerate(GLYPHS):
        if flags:
            im = image('IMG_%s%d' % (name, g), tex, CENTER(w, h), color=tint or 'COLOR_PURE_WHITE',
                       binding=ui.bind_alpha(path, {g + 1 + f: 100 for f in flags}, default=0))
        else:
            im = image('IMG_%s%d' % (name, g), tex, CENTER(w, h), color=tint or 'COLOR_PURE_WHITE', binding=bind_if('Visible', path, g + 1))
            set_bool(im, 'Visible', False)
        ims.append(im)
    return ims

CTL_B, CTL_GAP = 64, 10        # the card's transport buttons: size, gap
CTL_W = 3 * CTL_B + 2 * CTL_GAP
def _card_controls():
    """|<  play/pause  >| at the right of the card's subtitle line (a row in the card's container, after the card:
    Down from the card reaches it). Shown for an app with card controls; play/pause follows CARD_PLAYING."""
    W = 'COLOR_PURE_WHITE'
    def btn(i, kids_):
        return panel('BTN_CCtl%d' % i, [rect('RECT_CCtlHi', color=ACCENT, radius=CTL_B // 2, lp=FILL(), binding=ui.focus_binding())] + kids_,
                     LP(CTL_B, CTL_B, va='VALIGN_CENTER'), [ui.focusable(), ui.selectable(CARD_EVENTS[i])])
    def skip(back):
        tri = image('IMG_CSkipTri', 'audio_play', CENTER(32, 32), color=W, flip=back)
        bar = rect('RECT_CSkipBar', color=W, radius=3, lp=CENTER(5, 26))
        return stack('STACK_CSkip', [bar, tri] if back else [tri, bar], CENTER(), horizontal=True, padding=0)
    bars = stack('STACK_CPause', [rect('RECT_CPauseBar%d' % k, color=W, radius=3, lp=CENTER(8, 28)) for k in range(2)], CENTER(), horizontal=True, padding=8,
                 binding=bind_if('Visible', CINT(3), CARD_CONTROLS | CARD_PLAYING, op='GREATER_EQUAL'))
    play = image('IMG_CPlay', 'audio_play', CENTER(38, 38, m=(5, 0, 0, 0)), color=W,
                 binding=bind_if('Visible', CINT(3), (CARD_CONTROLS | CARD_PLAYING) - 1, op='LESS_EQUAL'))
    # No set_focus(1) (play/pause first): its constant binding reads a PhoneApp int, and on the first phone open after a
    # send that model registers after the screen has placed its focus, so the binding's first value made setFocus take
    # the screen's focus (Cross on a grid icon then pressed play/pause). Entering the row lands on the button used last.
    row = stack('STACK_CCtl', [btn(0, [skip(True)]), btn(1, [bars, play]), btn(2, [skip(False)])], LP(CTL_W, CTL_B), horizontal=True, padding=CTL_GAP,
                behaviors=[ui.row_nav(restore=True)])
    # right: the hint widget's margin 16 + its content's 32 + the card row's 16; bottom: on the subtitle line
    # (_card_content's PAN_CSubRow, CTL_B tall: over content 6 + row 10 + bar 4 + its margin 2 + padding 2)
    return panel('PAN_CCtl', [row], LP(CTL_W, CTL_B, ha='HALIGN_RIGHT', va='VALIGN_BOTTOM', m=(0, 0, 64, 24)),
                 binding=bind_if('Visible', CINT(3), CARD_CONTROLS, op='GREATER_EQUAL'))

def _card_content():           # art | glyph + NAME / title / subtitle / progress
    A = 112; TW = 752 - 2 * 16 - A - 24   # compact (a fifth row of icons must fit): card inner width 752, padding 16, gap 24
    art = panel('PAN_CArt', [rect('RECT_CArtBg', color='COLOR_GRAY_XDARK', radius=14)] + _palette('CGlyph', 72, 72, CINT(2), ACCENT, flags=(0, CARD_HOTKEY))
                + _palette('CArt', A, A, CINT(3), None, flags=(0, CARD_PLAYING, CARD_CONTROLS, CARD_CONTROLS | CARD_PLAYING)), LP(A, A, ha='HALIGN_LEFT', va='VALIGN_CENTER'))
    # (no small glyph by the name: a second palette on CINT(2) took it to 35 bindings, over the game's 32, a crash when
    # the card's app or Triangle state changed)
    head = label('TXT_CApp', ' ', 'WIDGET_SUBHEADER_TEXT', LP(TW, ha='HALIGN_LEFT'), color=ACCENT, size=26, binding=bind_text(CTEXT(2)))
    title = label('TXT_CTitle', ' ', 'WIDGET_HEADER_TEXT', LP(TW, ha='HALIGN_LEFT'),   # the whole width: the controls are on the line below color='COLOR_PURE_WHITE', size=36,
                  binding=bind_text(CTEXT(0)), behaviors=[marquee()], halign='LEFT')
    sub = label('TXT_CSub', ' ', 'WIDGET_SUBHEADER_TEXT', LP(TW - CTL_W - 12, ha='HALIGN_LEFT', va='VALIGN_CENTER'),   # room for the controls color='COLOR_TEXT_LIGHT_EMPHASIS_MEDIUM', size=30,
                binding=bind_text(CTEXT(1)), behaviors=[marquee()], halign='LEFT')
    sub = panel('PAN_CSubRow', [sub], LP(TW, CTL_B, ha='HALIGN_LEFT'))   # the subtitle line, as tall as the controls beside it (_card_controls)
    bar = meter('METER_CProgress', TW, 4, track='COLOR_PURE_WHITE', track_alpha=0x30, binding=bind_meter(CINT(0), CINT(1)),
                lp=LP(TW, 4, ha='HALIGN_LEFT', va='VALIGN_CENTER', m=(0, 2, 0, 0)))
    info = stack('STACK_CInfo', [head, title, sub, bar], LP(TW, ha='HALIGN_LEFT', va='VALIGN_CENTER'), padding=2)
    return stack('STACK_CRow', [art, info], LP(va='VALIGN_CENTER', m=(16, 10, 16, 10)), horizontal=True, padding=24)

def _card(t, grid, rows):
    """The card: a copy of the game's hint widget (focusable; Cross follows our link; focus posts CARD_FOCUS) in grid
    row 3 (made AUTO), shown while a card app exists."""
    r3 = rows.kid('Item', 3); r3.kid('type').check_text('SIZING_TYPE_PIXEL'); r3.geta('size')
    r3.drop_a('size'); r3.kid('type').set_text('SIZING_TYPE_AUTO')
    cont = t.named('PAN_Widget_Container'); w = t.named('PRE_Hint_Widget').clone()
    w.kid('Name').set_text('PRE_Custom_Card')
    sel = w.beh('selectable'); sel.replace_op(flowop(LINK))
    foc = w.beh('focus'); foc.append(V('HashParameter', CARD_FOCUS))
    w.behaviors().set_kids([w.beh('focusable'), foc, sel])      # no narration or _hintWidget context
    lp = w.kid('LayoutParams'); lm = lp.geta('leftMargin')
    for i, k in enumerate(('topMargin', 'bottomMargin')):
        a = lm.clone(); a.rename(k); a.set_raw(struct.pack('<d', 6.0 if k == 'topMargin' else 0.0)); lp.insert(i, a)
    slp = w.named('STACK_Content').kid('LayoutParams')
    for k in ('topMargin', 'bottomMargin'): slp.set_a_all(k, struct.pack('<d', 6.0))
    ch = w.named('PAN_Container').kid('Children')
    ch.keep_named('RECT_Background'); ch.append(_card_content())
    # navigation only moves between navigable containers: wrap the card like PAN_Widget_Container, visible with a card app
    box = cont.clone(); box.kid('Name').set_text('PAN_Custom_Card'); box.drop('BindingSet')
    # (not hidden by default: a container laid out while hidden keeps a stale rect, and navigation into it breaks)
    box.insert_before('Name', bind_if('Visible', CINT(2), 1, op='GREATER_EQUAL'))
    box.kid('DependencyLayoutParams').set_int('row', 3); box.kid('Children').set_kids([w, _card_controls()])   # (a column: Down -> controls)
    # last: the game's scripts index the grid's children (inserting the card before WPAN_AppList crashed the game as
    # the home screen was built)
    grid.kid('Children').append(box)
    # navigation between the grid's containers: raycast (by position, as the ATM screens do). Without it the card was
    # reachable from the app list only by Down from one icon, and Reminders not at all.
    fl = grid.beh('navigable').kid('NavData').kid('Flags'); fl.check_text('NAV_FLAGS_RESTORE_FOCUS_ON_NAVIGABLE_NAV')
    fl.set_text('NAV_FLAGS_RESTORE_FOCUS_ON_NAVIGABLE_NAV NAV_FLAGS_RAYCAST')
    # the 84 px the card row had: now the app list's top margin
    a = lm.clone(); a.rename('topMargin'); a.set_raw(struct.pack('<d', 16.0))
    t.named('WPAN_AppList').kid('LayoutParams').insert(0, a)

def tile():
    """Icon palette: [id >= ID_BASE: [id <= ID_MAX: disc + [id >= lo(g): [id <= hi(g): glyph g] ...]]]. Bounded on both
    sides: game app ids are hashes compared as int32, and every positive one is >= ID_BASE."""
    prog = Prog()
    glyphs = []
    for g, tex in enumerate(GLYPHS):
        lo = ID_BASE + g * ID_STRIDE
        img = image('IMG_Glyph%d' % g, tex, CENTER(72, 72), color=ACCENT) if g < NTINT else image('IMG_Picture%d' % g, tex, FILL(m=(8, 8, 8, 8)))
        inner = panel('PAN_GlyphHi%d' % g, [img], FILL(), binding=bind_if('Visible', '_cellphoneAppId', lo + ID_STRIDE - 1, op='LESS_EQUAL'))
        outer = panel('PAN_GlyphLo%d' % g, [inner], FILL(), binding=bind_if('Visible', '_cellphoneAppId', lo, op='GREATER_EQUAL'))
        set_bool(outer, 'Visible', False); glyphs.append(outer)
    disc = rect('RECT_Custom_Disc', color=ICON_BG, radius=64, lp=FILL(m=(8, 8, 8, 8)), binding=bind_if('Visible', '_cellphoneAppId', ID_TINT_MAX, op='LESS_EQUAL'))
    hi = panel('PAN_Custom_IconHi', [disc] + glyphs, FILL(), binding=bind_if('Visible', '_cellphoneAppId', ID_MAX, op='LESS_EQUAL'))
    set_bool(hi, 'Visible', False)
    p = panel('PAN_Custom_Icon', [hi], FILL(), binding=bind_if('Visible', '_cellphoneAppId', ID_BASE, op='GREATER_EQUAL'))
    set_bool(p, 'Visible', False)
    prog.root.named('PAN_Icon').kid('Children').append(p)
    return prog

TARGETS = [('phone_launcher', launcher, F_LAUNCHER), ('homescreen_main', home, F_HOME), ('app_tile', tile, F_TILE)]

# How the cave finds each file the game loads: a name only that file holds (checked by make check). Page i's needle is
# the element name of PAGE_SCENES[i]'s screen.
NEEDLES = {'phone_launcher': 'app_homescreen_view', 'homescreen_main': 'GRD_HomeScreenContent', 'app_tile': 'CIRC_App_Highlight'}
SB_NEEDLE = 'SCRN_App_Sandbox_Main'
PAGE_NEEDLES = [None, 'SCRN_App_Sandbox_Another_Screen', 'SCRN_Texture_Display_Only_Main', 'SCRN_Crypto_App_Blocked',
                'SCRN_App_News_Blocked', 'SCRN_App_Vehicle_Management_Blocked', 'SCRN_Crypto_App_Splash',
                'SCRN_App_Property_Management_Splash']
EDIT_CAP = 256 << 10      # room for each framework file the host makes (the edited home screen is 77 KB)

def programs():
    """[(name, edit program bytes, needle)]: what the host does to each framework file, from our code alone"""
    ui.MODELS[:] = MODELS
    return [(name, fn(), NEEDLES[name]) for name, fn, _ in TARGETS]

def _cstr(s): return '"%s"' % s.replace('\\', '\\\\').replace('"', '\\"')

def build(out):
    """Write out/files.h for the host: the framework's edit programs and the needles the cave finds files by. Needs no
    game files: the host runs the programs on the console's own files as the game loads them (runtime/edit.c)."""
    assert len(PAGE_NEEDLES) == ui.NPAGES
    L = ['// generated by phonekit.framework.build: edit programs (our own bytes and element names)', '#include <stdint.h>']
    ents = []
    for name, p, needle in programs():
        prog = p.bytes()
        L.append('static const uint8_t PROG_%s[%d] = {%s};' % (name, len(prog), ','.join(str(x) for x in prog)))
        ents.append('{"%s",%s,PROG_%s,%d}' % (name, _cstr(needle), name, len(prog)))
        print('%-18s edit program %6d bytes, found by %s' % (name, len(prog), needle))
    L.append('struct jf { const char *name, *needle; const uint8_t *prog; uint32_t proglen; };')
    L.append('static const struct jf FILES[] = {%s};' % ','.join(ents))
    L.append('#define NFILES %d\n#define EDIT_CAP %du' % (len(ents), EDIT_CAP))
    L.append('#define SB_NEEDLE %s   // app_sandbox_main: the app screens replace it' % _cstr(SB_NEEDLE))
    L.append('static const char *const PAGE_NEEDLE[%d] = {%s};   // page i: its spare game screen (PAGE_SCENES)'
             % (ui.NPAGES, ','.join('0' if n is None else _cstr(n) for n in PAGE_NEEDLES)))
    L.append('#define NPAGES %d   // screens of a multi-screen app\n#define NVPAGES %d   // pages of a single-screen app' % (ui.NPAGES, ui.VPAGES))
    L.append('static const uint32_t PAGE_HASH[NVPAGES] = {%s};   // ui.goto(n) events' % ','.join('0x%08xu' % joaat(('PAGE_%d' % n).lower()) for n in range(ui.VPAGES)))
    L.append('#define PAGE_UP_HASH 0x%08xu   // ui.UP: single-screen apps: back to the last tab' % joaat(ui.UP.lower()))
    L.append('#define NGLYPHS %d' % len(GLYPHS))
    L.append('#define CARD_FOCUS_HASH 0x%08xu' % joaat(CARD_FOCUS.lower()))
    L.append('static const uint32_t CARD_EV_HASH[3] = {%s};   // the card controls (CARD_EVENTS)' % ','.join('0x%08xu' % joaat(e.lower()) for e in CARD_EVENTS))
    L.append('#define CARD_CONTROLS 0x%x\n#define CARD_PLAYING 0x%x\n#define CARD_HOTKEY 0x%x' % (CARD_CONTROLS, CARD_PLAYING, CARD_HOTKEY))
    L.append('#define CARD_OPEN_HASH 0x%08xu' % joaat(CARD_OPEN.lower()))
    os.makedirs(out, exist_ok=True)
    open(os.path.join(out, 'files.h'), 'w').write('\n'.join(L) + '\n')

def check(out):
    """Maintainers, with the game's UI files (GTA6_UI_DIR): each program runs on its original, each needle is in exactly
    one game file, and no program carries a run of game bytes (tools/audit.py). out/rbf/: the results, to look at
    (game-derived: git-ignored, never share them)."""
    import sys
    from .edits import apply
    from .picture import key
    sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'tools'))
    import audit
    os.makedirs(os.path.join(out, 'rbf'), exist_ok=True)
    files = {f[:-4]: open(os.path.join(D, f), 'rb').read() for f in os.listdir(D) if f.endswith('.zmt')}
    origs = dict((name, orig) for name, _, orig in TARGETS)
    def unique(needle, want):
        hits = sorted(h for h, b in files.items() if needle.encode('latin1') + b'\0' in b)
        assert hits == [want], '%s is in %s, expected only %s' % (needle, hits, want)
    for name, p, needle in programs():
        r = apply(p.bytes(), files[origs[name]]); unique(needle, origs[name])
        open(os.path.join(out, 'rbf', name + '.rbf'), 'wb').write(r)
        from .app import _binding_limit; from .rbftree import parse as _parse
        _binding_limit(_parse(r)[1], name)   # (over 32 to one value: the game crashes when it changes)
        bad = sum(len(audit.check(f, '%s fragment %d' % (name, i), report=True)) for i, f in enumerate(p.frags))   # our subtrees
        assert not bad, '%s: %d run(s) of game bytes in its program' % (name, bad)
        print('%-18s ok: %d -> %d bytes' % (name, len(files[origs[name]]), len(r)))
    unique(SB_NEEDLE, F_SANDBOX)
    for nm, needle in zip(PAGE_SCENES, PAGE_NEEDLES):
        if nm: unique(needle, '%016x' % key(nm))
    print('needles ok')

if __name__ == '__main__':
    import sys
    build(os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else 'build'))
