/*
 * xbox_settings_rows.c - a setting as a menu row (xbox_settings_rows.h).
 * No ImGui and no SDL: the overlay and a title's own options menu both read
 * their rows here.
 */
#include "xbox_settings_rows.h"

#include "apu_gp.h"
#include "input_map.h"
#include "nv2a_backend_common.h"
#include "nv2a_filmup.h"
#include "nv2a_texscale.h"
#include "nv2a_texup.h"
#include "pad_glyphs.h"
#include "recomp_patch.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_MSC_VER)
#define strcasecmp _stricmp
#else
#include <strings.h>
#endif

static const char *const n_aspect[]    = { "4:3", "16:9", "16:10", NULL };
static const char *const n_filter[]    = { "Nearest", "Linear", "Integer", NULL };
static const char *const n_overscan[]  = { "Show all", "Crop (TV safe area)", "Fill height", NULL };
static const char *const n_timing[]    = { "Legacy (when ready)", "Auto (display link)", "Aimed (0.2)", NULL };
static const char *const n_frame_pacing[] = { "Automatic", "Low latency", "Smooth", NULL };
static const char *const n_online[] = { "Off", "Internet", "Local network", NULL };
static const char *const n_fit[]       = { "Letterbox", "Fill 16:10 (crops the sides)", NULL };
static const char *const n_aniso[]     = { "Off", "2x", "4x", "8x", "16x", NULL };
static const char *const n_lod[]       = { "Off", "Auto (from the render scale)", "-0.5", "-1.0", "-1.5", NULL };
static const char *const n_renderer[]  = { "Standard", "Native", NULL };
static const char *const n_aa[]        = { "Off", "FXAA", "SMAA", NULL };
static const char *const n_speakers[]  = { "Auto", "Stereo", "5.1", NULL };
static const char *const n_custom_level[] = { "Off", "Quieter", "Match game music", "Louder", NULL };
static const char *const n_lfe_lowpass[] = { "Off", "80 Hz", "100 Hz", "120 Hz", NULL };
#if defined(__ANDROID__)
static const char *const n_vibration[] = { "Auto", "Controller", "This device", "Off", NULL };
static const char *const n_touch[]     = { "Auto (hidden while a controller is used)", "Always", "Off", NULL };
#endif
#if defined(__ANDROID__)
#endif
static const char *const n_face[]      = { "Xbox layout", "Nintendo layout", NULL };
static const char *const n_scheme[]    = { "Xbox layout", "PS2 layout", NULL };
static const char *const n_first_pad[] = { "Player 1", "Player 2", NULL };
static const char *const n_background[] = { "Keep playing", "Nothing pressed", NULL };
static const char *const n_ui_scale[]  = { "Off", "2x", "4x", NULL };
static const char *const n_texup[]     = { "Off", "AMD FSR 1", NULL };
static const char *const n_filmup[]    = { "Off", "AMD FSR 1", NULL };
static const char *const n_texup_sc[]  = { "2x", "4x", NULL };
static const char *const n_glyphs[]    = { "Auto (the controller in use)", "Xbox (original)", "Xbox (modern: LB RB LT RT)", "PlayStation (DualShock 3, 4)", "PlayStation 5 (DualSense)", "Nintendo", "Steam (Deck, Steam Controller)", "Positional (any pad)", "Keyboard", NULL };
_Static_assert(sizeof n_glyphs / sizeof n_glyphs[0] == XBOX_GLYPHS_MODE_COUNT + 1, "one name per glyph mode, in pad_glyphs.h order");
static const char *const n_units[]     = { "mph (as shipped)", "km/h", NULL };
static const char *const n_language[]  = { "English", "Japanese", "German", "French", "Spanish", "Italian", "Korean", "Chinese", "Portuguese", "Dutch", "Swedish", NULL };
static const char *const n_ultrawide[] = { "Off", "21:9", "32:9", "Window", NULL };
static const char *const n_vehicle_detail[] = { "Original", "Far (2x)", "Farthest (4x)", NULL };
static const char *const n_scenery_detail[] = { "Original", "Far", NULL };
static const char *const n_score_board[] = { "Original", "Smooth", NULL };
static const char *const n_rival_marker[] = { "Original", "Farther", NULL };
static const char *const n_crashnav_map[] = { "Full width", "4:3", NULL };
static const char *const n_pictures[] = { "Stretched", "Blurred sides", "Black bars", NULL };
static const char *const n_power[]     = { "Maximum (~14 W on Deck)", "Balanced (~10 W, recommended)", "Battery saver (~8 W)", "Auto (adapts)", NULL };
/* Off the Steam Deck the watts are somebody else's: the names alone. */
static const char *const n_power_plain[] = { "Maximum", "Balanced (recommended)", "Battery saver", "Auto (adapts)", NULL };

static const xbox_setting_row k_rows[XS_COUNT] = {
    [XS_DISPLAY_FULLSCREEN] = { "Fullscreen", "Borderless fullscreen on the desktop.", 1, XS_FMT_PLAIN, NULL, 0, NULL },
    [XS_DISPLAY_ASPECT] = { "Aspect ratio", "16:9 draws the game in widescreen. 16:10 is the same widescreen with a little more above and below, for 16:10 screens such as the Steam Deck's.", 1, XS_FMT_PLAIN, n_aspect, 0, NULL },
    [XS_DISPLAY_FILTER] = { "Filter", "How the picture is scaled to the window.", 1, XS_FMT_PLAIN, n_filter, 0, NULL },
    [XS_DISPLAY_OVERSCAN] = { "Overscan", "Crop cuts the TV border all round. Fill height drops the top and bottom border and stretches to the full height (about 7% taller); the sides stay.", 1, XS_FMT_PLAIN, n_overscan, 0, NULL },
    [XS_DISPLAY_FIT] = { "Present fit", "A 16:9 picture on this 16:10 screen: Letterbox shows it whole with bars above and below, Fill 16:10 fills the height and crops the sides. Aspect ratio 16:10 shows the whole picture with no bars.", 1, XS_FMT_PLAIN, n_fit, 0, NULL },
#if defined(__ANDROID__)
    [XS_GRAPHICS_RENDER_SCALE] = { "Resolution", "The size the game draws its picture at, before it is fitted to the screen. The first is the Xbox's own.", 1, XS_FMT_SIZE, NULL, 0, NULL },
#else
    [XS_GRAPHICS_RENDER_SCALE] = { "Resolution", "The size the game draws its picture at, before it is fitted to the screen. The first is the Xbox's own.", 1, XS_FMT_SIZE, NULL, 0, NULL },
#endif
    [XS_GRAPHICS_ANISO] = { "Anisotropic filtering", "Sharper textures at a slant, like the road ahead. Costs GPU time.", 1, XS_FMT_PLAIN, n_aniso, 0, NULL },
    [XS_GRAPHICS_AA] = { "Anti-aliasing", "Smooths jagged edges. FXAA is one cheap pass; SMAA takes three and looks cleaner.", 1, XS_FMT_PLAIN, n_aa, 0, NULL },
    [XS_GRAPHICS_SHARPEN] = { "Sharpening", "Contrast-adaptive sharpening (AMD CAS). Offsets the softness from anti-aliasing and scaling up.", 0.05, XS_FMT_PERCENT, NULL, 0, NULL },
    [XS_GRAPHICS_RENDERER] = { "Renderer", "Native is the new renderer, still being tried out; it has no HDR. Standard is the one the game has always used.", 1, XS_FMT_PLAIN, n_renderer, 0, NULL },
    [XS_AUDIO_VOLUME] = { "Master volume", "The game's sound level.", 0.05, XS_FMT_PERCENT, NULL, 0, NULL },
    [XS_AUDIO_MUTE] = { "Mute", "Silences the game.", 1, XS_FMT_PLAIN, NULL, 0, NULL },
    [XS_AUDIO_MUTE_BG] = { "Mute in the background", "Silences the game while its window is not in front.", 1, XS_FMT_PLAIN, NULL, 0, NULL },
    [XS_AUDIO_SPEAKERS] = { "Speakers", "Auto uses 5.1 when the system's sound output is 5.1 or more, otherwise stereo.", 1, XS_FMT_PLAIN, n_speakers, 0, NULL },
    [XS_AUDIO_FX_LEVEL] = { "Surround effects (reverb) level", "5.1 only. The level of the game's reverb sends, which play dry here because no effect DSP runs.", 0.05, XS_FMT_PERCENT, NULL, 0, NULL },
    [XS_AUDIO_MIXER] = { "Mixer", "Gains, sends, LFE and a limiter over the game's sound buses; the Mixer page is below. Off keeps the game's own mix.", 1, XS_FMT_PLAIN, NULL, 0, NULL },
    [XS_INPUT_DEADZONE] = { "Stick deadzone", "How far the stick can move before it counts as centred.", 1638.0, XS_FMT_PERCENT_OF_MAX, NULL, 0, NULL },
    [XS_INPUT_TRIGGER_DEADZONE] = { "Trigger deadzone", "How far a trigger can be pulled and still count as released.", 13.0, XS_FMT_PERCENT_OF_MAX, NULL, 0, NULL },
    [XS_INPUT_RUMBLE] = { "Rumble strength", "1.0 is the original Xbox rumble. Higher strengthens the weaker rumbles; the strongest stays at full. 0 turns rumble off.", 0.25, XS_FMT_GAIN, NULL, 0, NULL },
    [XS_INPUT_FACE_LAYOUT] = { "Face buttons", "Nintendo layout is for pads with A on the right and B below. It swaps A with B and X with Y, in the game and here.", 1, XS_FMT_PLAIN, n_face, 0, NULL },
    [XS_INPUT_CONTROL_SCHEME] = { "Driving controls", "PS2 layout uses the PlayStation 2 version's driving controls: accelerate on the bottom face button, brake on the left one, boost on the right shoulder, look back on the left shoulder. Applies only while driving.", 1, XS_FMT_PLAIN, n_scheme, 0, NULL },
    [XS_INPUT_FIRST_PAD] = { "First controller", "Player 1: the first controller to press a button is player 1, and the keyboard drives the same player. Player 2: the keyboard is player 1 alone and controllers start at player 2, so a keyboard and a controller can play split screen. Press a button on each controller after a change.", 1, XS_FMT_PLAIN, n_first_pad, 0, NULL },
    [XS_POWER_MODE] = { "Power mode", "Maximum busy-waits throughout (steadiest, hottest). Balanced sleeps, then spins for the last 8 ms of each frame (steady 60). Battery saver only sleeps (coolest, with an occasional small dip). Auto picks the spin as it goes: less while frames are steady, more when they come late.", 1, XS_FMT_PLAIN, n_power, 0, NULL },
    [XS_ADVANCED_PERF] = { "Performance overlay", "FPS and frame-time graph in the corner. Greetings to the DF team!", 1, XS_FMT_PLAIN, NULL, 0, NULL },
    [XS_GAME_SPEED_UNITS] = { "Speed units", "Speed and distance in km/h and metres instead of mph and miles, using the game's own metric display. Text stays English.", 1, XS_FMT_PLAIN, n_units, 0, NULL },
    [XS_DISPLAY_HUD_FIX] = { "Widescreen HUD", "In 16:9 the game stretches its HUD with the picture. On keeps the HUD at its 4:3 proportions, pinned to the screen edges. Nothing changes in 4:3.", 1, XS_FMT_PLAIN, NULL, 0, NULL },
    [XS_DISPLAY_ULTRAWIDE] = { "Ultrawide", "For displays wider than 16:9, with Aspect set to 16:9. Races fill the whole width, showing more at the sides without stretching. Menus, loading screens and videos stay 16:9 in the middle. Window matches the window's or screen's own shape.", 1, XS_FMT_PLAIN, n_ultrawide, 0, NULL },
    [XS_GRAPHICS_BLOOM] = { "Bloom", "How strong the game's own bloom is. 100% is the original.", 0.1, XS_FMT_PERCENT, NULL, 0, NULL },
    [XS_GRAPHICS_MOTION_BLUR] = { "Motion blur", "How strong the game's own motion blur is. 100% is the original.", 0.1, XS_FMT_PERCENT, NULL, 0, NULL },
    [XS_GRAPHICS_CRASH_60FPS] = { "60 fps crash cameras", "The game drops to 30 fps in its crash and takedown cameras. On keeps them at 60. Needs a fast machine: if 60 can't be held, the game itself slows down, not just the picture. Leave it off on a Steam Deck or other handheld.", 1, XS_FMT_PLAIN, NULL, 0, NULL },
    [XS_GRAPHICS_SPLIT_60FPS] = { "60 fps split screen", "Two-player split screen runs at 30 fps in the original. On runs it at 60 and draws the scene twice per frame. Needs a fast machine: if 60 can't be held, the game itself slows down. Leave it off on a Steam Deck or other handheld.", 1, XS_FMT_PLAIN, NULL, 0, NULL },
    [XS_GRAPHICS_HIGH_REFRESH] = { "High refresh rate", "Draws the game at your display's refresh rate instead of 60 fps, for 120, 144 Hz and faster displays. The game itself still runs at its own 60 steps a second; cars and the camera move smoothly between them. Menus, split screen, and crash cameras unless 60 fps crash cameras is on, stay at the game's own rate. Adds up to one 60 Hz step of delay. Needs a fast machine: every frame is drawn at the full render scale.", 1, XS_FMT_PLAIN, NULL, 0, NULL },
    [XS_AUDIO_SPLIT_MUSIC] = { "Music in split screen", "The original plays no music in split screen. On plays EA GAMES TRAX or your custom music in two-player Race and Road Rage, as in one-player.", 1, XS_FMT_PLAIN, NULL, 0, NULL },
    [XS_GRAPHICS_LOD_BIAS] = { "Texture sharpness (LOD bias)", "With a render scale above 1x, picks sharper texture levels so the extra pixels show detail. Auto uses -0.5 at 2x and -1.0 at 4x.", 1, XS_FMT_PLAIN, n_lod, 0, NULL },
    [XS_GRAPHICS_DITHER] = { "Dither", "Faint noise added when scaling to the window, to hide banding in smooth gradients such as the sky. Metal only for now. Text and HUD at their exact size are unchanged.", 1, XS_FMT_PLAIN, NULL, 0, NULL },
    [XS_GRAPHICS_VEHICLE_DETAIL] = { "Vehicle detail distance", "How far away rival cars and traffic keep their detailed models before the game swaps in simpler ones. Far doubles the console's distance, Farthest quadruples it. Costs GPU time with many vehicles on screen. Scenery, the track and where traffic appears stay the same.", 1, XS_FMT_PLAIN, n_vehicle_detail, 0, NULL },
    [XS_GRAPHICS_SCENERY_DETAIL] = { "Scenery detail distance", "How far away trees and other roadside objects keep their detailed models before the game swaps in simpler ones. Original is the console's distance; Far moves the swap further out, so trees no longer change shape as you come round a bend. Costs a little GPU time.", 1, XS_FMT_PLAIN, n_scenery_detail, 0, NULL },
    [XS_INPUT_GLYPHS] = { "Button prompts", "The button icons in the game's menus and hints. Auto follows the controller you used last. Xbox (original) is the game's own art. Positional works with any pad: a diamond of four dots, with the button to press filled. Keyboard shows key caps. Auto picks it while you play on the keyboard. The game's text and videos still name Xbox buttons.", 1, XS_FMT_PLAIN, n_glyphs, 0, NULL },
    [XS_AUDIO_LFE_LOWPASS] = { "Subwoofer low-pass (LFE)", "120 Hz matches the console's Dolby Digital encoder. Off sends the full-range LFE feed.", 1, XS_FMT_PLAIN, n_lfe_lowpass, 0, NULL },
    [XS_DISPLAY_PRESENT_TIMING] = { "Frame presentation", "When a finished frame goes to the display. Auto: on macOS 14 and later each frame goes out at a refresh the system names (a display link), and the game's clock follows those refreshes, on fixed, variable-refresh and ProMotion displays alike; on older macOS as Aimed. Aimed: each frame is timed for one refresh (the Auto of 0.2). Legacy: as soon as it is ready. The performance overlay's on-glass line shows the result.", 1, XS_FMT_PLAIN, n_timing, 0, NULL },
    [XS_ADVANCED_PERF_STEPS] = { "Graph: simulation steps", "Marks frames where the game ran more than one simulation step on the frame-time graph. It does that when its frame rate drops.", 1, XS_FMT_PLAIN, NULL, 0, NULL },
    [XS_ADVANCED_DIAG_LOG] = { "Diagnostic logging", "Off logs only errors and a few start-up facts. On writes the full log (about 830 KB a run at most, the last three runs kept), and bug reports include it. To capture a problem: switch it on, restart so the log has the start, reproduce it, then create the report.", 1, XS_FMT_PLAIN, NULL, 0, NULL },
    [XS_GRAPHICS_UI_SCALE] = { "Menu and HUD upscaling", "Redraws the game's 2D art (menu text, HUD, icons, logos) at 2x or 4x with an edge-following scaler (Super-xBR), for render scales above 1x. The 3D world is untouched. Sharper versions are made in the background and kept on disk, so new art can look unscaled at first. Uses more texture memory.", 1, XS_FMT_PLAIN, n_ui_scale, 0, NULL },
    [XS_INTERFACE_MENU_ENTRY] = { "Entry in the game's menu", "Adds TAKEDAWN SETTINGS to the game's Settings menu (Driver Details > Settings). It opens this menu, like the hotkey. From the next time that menu opens.", 1, XS_FMT_PLAIN, NULL, 0, NULL },
    [XS_AUDIO_CUSTOM_LEVEL] = { "Custom music loudness", "Modern songs are mastered louder than the game's music, and the game plays them louder still, so they distort. Match game music brings each song to the level of EA GAMES TRAX with a slow gain that never pumps within a song. Quieter and Louder sit 4 dB below and above that. Off plays songs as the game sends them. Custom music only.", 1, XS_FMT_PLAIN, n_custom_level, 0, NULL },
    [XS_DISPLAY_SCORE_BOARD] = { "Score board", "The SCORE board at the top of the screen. Original is the console's look: the dark plate behind the score vanishes a moment after its text fades. Smooth fades the plate with the text, and fades the board back in after a crash camera.", 1, XS_FMT_PLAIN, n_score_board, 0, NULL },
    [XS_DISPLAY_RIVAL_MARKER] = { "Rival marker switch", "The marker over a rival car is a small arrow far away and its race position (4th) near. Original is the console's: it changes at 35 metres, checked twice a second, so a rival you close on can be nearer when it changes. Farther shows the position from 60 metres and the arrow again past 75, checked every frame, so the change is earlier and does not flip back and forth.", 1, XS_FMT_PLAIN, n_rival_marker, 0, NULL },
    [XS_AUDIO_MENU_SOUNDS] = { "Menu sounds", "This menu clicks with the game's own menu sounds, read from your copy of the game.", 1, XS_FMT_PLAIN, NULL, 0, NULL },
    [XS_GRAPHICS_HDR] = { "HDR", "High dynamic range output on a display that can show it (on macOS: a display with HDR or XDR brightness headroom; on Steam Deck and Linux: game mode with HDR switched on in the display settings; on Windows: Use HDR switched on for the display in Windows' display settings). The game's light keeps its strength: lamps, brake lights, sparks, the boost glow and the sun go brighter than white, while the HUD and menus stay at their own brightness. Off is the original picture.", 1, XS_FMT_PLAIN, NULL, 0, NULL },
    [XS_GRAPHICS_HDR_PEAK] = { "Peak brightness", "The brightest the display can show. Display uses what the display reports (on a Steam Deck that is right). To set it by eye: raise it until the symbol in the box disappears into the bright background, then stop.", 50.0, XS_FMT_NITS, NULL, 0, NULL },
    [XS_GRAPHICS_HDR_PAPER] = { "Paper white", "How bright the game's ordinary white is: the scene's overall brightness. Light above it uses the room up to the peak. Raise it if the whole picture looks dimmer than without HDR. The box shows paper white (left) beside the HUD's white (right).", 10.0, XS_FMT_NITS, NULL, 0, NULL },
    [XS_GRAPHICS_HDR_HUD] = { "HUD and menu brightness", "How bright the HUD, the game's menus and its text are. Same as paper white unless set.", 10.0, XS_FMT_NITS, NULL, 0, NULL },
    [XS_GRAPHICS_HDR_SHADOWS] = { "Shadows", "Deepens the dark parts of the picture. 1.00 is the game's own, as it looks without HDR; higher makes shadows and night darker without touching the bright parts. 1.10 suits an OLED in a dark room; above 1.20 the darkest steps start to merge.", 0.05, XS_FMT_GAIN, NULL, 0, NULL },
    [XS_GRAPHICS_HDR_HIGHLIGHTS] = { "Highlight gain", "Strengthens the light above paper white (lamps, sparks, flames) before it rolls off to the peak. 1.00 is as the game stacks it; more helps a display with little room above paper white.", 0.1, XS_FMT_GAIN, NULL, 0, NULL },
    [XS_GRAPHICS_HDR_DECODE] = { "Gamma", "How the game's colours become light: 2.2 as a TV shows it, or the sRGB curve (lighter near black).", 1, XS_FMT_PLAIN, NULL, 0, NULL },
    [XS_DISPLAY_FRAME_PACING] = { "Frame pacing", "Low latency shows each frame at the first refresh it can make. Smooth keeps one finished frame in hand, so a late frame does not show as a repeated one; it adds one refresh (16.7 ms at 60 Hz) to the delay from the pad to the screen. Automatic picks Smooth on the Steam Deck and Low latency elsewhere. On a variable-refresh display (G-Sync, FreeSync) or one well above 60 Hz there is no queue to keep, and Smooth works like Low latency.", 1, XS_FMT_PLAIN, n_frame_pacing, 0, NULL },
    [XS_GAME_RACE_CLOCK] = { "Potato mode", "Keeps the race at real speed on a slow machine by skipping frames. Without it, a machine under 60 fps runs the race in slow motion until the first crash. Leave it off on a fast PC: at 60 fps it gains nothing, and lap times can come out a few seconds slower.", 1, XS_FMT_PLAIN, NULL, 0, NULL },
    [XS_AUDIO_CUSTOM_AT_START] = { "Custom music at start", "With a music folder chosen, the game starts on the custom soundtrack you last picked in Driver Details > Settings > EA GAMES TRAX (the first one until you pick), so you do not have to pick it every time. Picking EA GAMES TRAX there starts it on EA GAMES TRAX from then on. Off starts on EA GAMES TRAX every time, as the original does.", 1, XS_FMT_PLAIN, NULL, 0, NULL },
    [XS_GRAPHICS_TEXUP] = { "Texture upscale", "Sharpens the textures of the world (signs, buildings, cars) on the graphics card while you play, with AMD FSR 1: an edge-aware upscale to twice the size, then a light sharpen. A texture first shows as the game has it and turns sharp a moment later. Sharpened textures are kept on disk, so the next race has them at once. See-through parts (fences, trees) keep the game's own edges. Uses more video memory. Off shows the game's own textures.", 1, XS_FMT_PLAIN, n_texup, 0, NULL },
    [XS_GRAPHICS_TEXUP_SCALE] = { "Upscale scale", "How much larger the sharpened textures are. 4x looks finer up close, but it needs four times the video memory of 2x and takes longer to fill in. Textures over 256 pixels a side get 2x.", 1, XS_FMT_PLAIN, n_texup_sc, 0, NULL },
    [XS_GRAPHICS_TEXUP_ROADS] = { "Upscale road surfaces", "Off leaves the road surfaces as the game has them: the upscalers can make their fine grain look noisy. On upscales them too.", 1, XS_FMT_PLAIN, NULL, 0, NULL },
    [XS_DISPLAY_CRASHNAV_MAP] = { "Crash Nav map", "The map in Crash Nav (Select Location) with Widescreen HUD on in 16:9. Full width spreads the map, its route and its markers across the screen like the frame around it. 4:3 keeps the map the shape of the rest of the menu, with the frame beside it.", 1, XS_FMT_PLAIN, n_crashnav_map, 0, NULL },
    [XS_GRAPHICS_TEXUP_PRELOAD] = { "Upscale while loading", "Does most of the sharpening during the loading screen and the countdown, so the first race on a new track has less of it to do; a fast PC can leave it off.", 1, XS_FMT_PLAIN, NULL, 0, NULL },
    [XS_DISPLAY_PICTURES] = { "4:3 pictures", "The game's full-screen pictures (loading screens, the films behind the menus, the Crash Nav map) with Widescreen HUD on in 16:9. They are 4:3: Blurred sides (the default) keeps them 4:3 with a blurred, darker copy beside them, Black bars with dark sides. Stretched spreads them across the screen, as the original does in widescreen.", 1, XS_FMT_PLAIN, n_pictures, 0, NULL },
    [XS_GRAPHICS_FILMUP] = { "Film upscale", "Sharpens the game's films (the intro, the menu background) on the graphics card while they play: first a light pass over the square blocks of the video compression, then an upscale to twice the size with AMD FSR 1. Off shows the films as the game has them. Races are not affected.", 1, XS_FMT_PLAIN, n_filmup, 0, NULL },
    [XS_ONLINE_MODE] = { "Online play", "Internet: the game's Xbox Live menus play through the lobby server in the Server row below. Local network: this copy runs a lobby for the computers on your network. Off: as a console without a network cable. From the next start.", 1, XS_FMT_PLAIN, n_online, 0, NULL },
    [XS_ONLINE_REACTIONS] = { "Quick reactions", "Shows the quick reactions (GG, LET'S GO! and the like) the other players send with the d-pad in the game lobby and on the results screen. Off hides them; the reactions are still sent.", 1, XS_FMT_PLAIN, NULL, 0, NULL },
    [XS_GAME_LANGUAGE] = { "Language", "The language of the game's text, speech and films, as an Xbox set to that language would show them. Only the languages on your disc are offered.", 1, XS_FMT_PLAIN, n_language, 0, NULL },
    [XS_GRAPHICS_SOFTBODY] = { "Soft-body damage", "Cars crumple, tear and bend where they are hit, with the game's own sparks and debris where metal rips, instead of only losing panels. Drawn only: handling and the race are unchanged. Costs CPU in big pile-ups.", 1, XS_FMT_PLAIN, NULL, 0, NULL },
    [XS_AUDIO_HRTF] = { "3D audio (HRTF)", "The console's own 3D sound: sounds the game places around you are filtered as each ear would hear them, so you can tell where they come from, best on headphones. Off plays them unfiltered.", 1, XS_FMT_PLAIN, NULL, 0, NULL },
    [XS_INPUT_BACKGROUND] = { "Controllers in the background", "What the game reads from the controllers while its window is not in front. Keep playing: the controllers work as usual. Nothing pressed: the game sees no buttons until the window is back in front and you let go of the buttons, as it already does with the keyboard.", 1, XS_FMT_PLAIN, n_background, 0, NULL },
#if defined(__ANDROID__)
    [XS_INPUT_VIBRATION] = { "Vibration", "Where rumble goes. Auto uses this device's vibrator while its built-in controls are in use. External controllers don't rumble on Android; This device vibrates anyway.", 1, XS_FMT_PLAIN, n_vibration, 0, NULL },
    [XS_INPUT_TOUCH] = { "Touch controls", "On-screen controls. In a race: steer with the left thumb anywhere on the left half, GAS, BRAKE and BOOST on the right (BOOST keeps accelerating). In menus: a d-pad and A B X Y. Pause and this menu are at the top, left of centre. Auto hides them while a controller is used and shows them again when you touch the screen.", 1, XS_FMT_PLAIN, n_touch, 0, NULL },
    [XS_INPUT_TOUCH_OPACITY] = { "Touch controls opacity", "How solid the on-screen controls look.", 0.1, XS_FMT_PERCENT, NULL, 0, NULL },
    [XS_INPUT_TOUCH_SCALE] = { "Touch controls size", "100% suits a phone or a 6-7 inch handheld held in both hands.", 0.1, XS_FMT_PERCENT, NULL, 0, NULL },
    [XS_INPUT_TOUCH_AUTO_GAS] = { "Touch: accelerate automatically", "In a race the car accelerates by itself; hold BRAKE to slow down or reverse. Touch controls only.", 1, XS_FMT_PLAIN, NULL, 0, NULL },
#endif
};

/* One line for a menu with a hint band: XS_BRIEF_MAX characters at most. */
static const char *const k_brief[XS_COUNT] = {
    [XS_DISPLAY_FULLSCREEN] = "Fill the whole screen.",
    [XS_DISPLAY_ASPECT] = "The shape of the picture: 4:3 or widescreen.",
    [XS_DISPLAY_FILTER] = "How the picture is scaled to the window.",
    [XS_DISPLAY_OVERSCAN] = "Crop the border a TV would have hidden.",
    [XS_DISPLAY_FIT] = "How a 16:9 picture sits on a 16:10 screen.",
    [XS_GRAPHICS_RENDER_SCALE] = "The size the game draws its picture at.",
    [XS_GRAPHICS_ANISO] = "Sharper textures at a slant, like the ground ahead.",
    [XS_GRAPHICS_AA] = "Smooths jagged edges. SMAA is the cleaner one.",
    [XS_GRAPHICS_SHARPEN] = "Offsets the softness of scaling and anti-aliasing.",
    [XS_GRAPHICS_RENDERER] = "Native is the new renderer, still being tried out.",
    [XS_AUDIO_VOLUME] = "The game's sound level.",
    [XS_AUDIO_MUTE] = "Silences the game.",
    [XS_AUDIO_MUTE_BG] = "Silences the game while its window is not in front.",
    [XS_AUDIO_SPEAKERS] = "Stereo or 5.1. Auto follows the system's output.",
    [XS_AUDIO_FX_LEVEL] = "The level of the reverb sounds. 5.1 only.",
    [XS_AUDIO_MIXER] = "Use the port's sound mixer instead of the game's mix.",
    [XS_INPUT_DEADZONE] = "How far a stick moves before it counts.",
    [XS_INPUT_TRIGGER_DEADZONE] = "How far a trigger is pulled before it counts.",
    [XS_INPUT_RUMBLE] = "How strong the rumble is. 1.00 is the original.",
    [XS_INPUT_FACE_LAYOUT] = "Swap A with B and X with Y, for Nintendo pads.",
    [XS_INPUT_CONTROL_SCHEME] = "Drive with the Xbox or the PlayStation 2 buttons.",
    [XS_INPUT_FIRST_PAD] = "Which player the first controller is.",
    [XS_POWER_MODE] = "Steadier frames, or less heat and longer battery life.",
    [XS_ADVANCED_PERF] = "Show the frame rate and a graph in the corner.",
    [XS_GAME_SPEED_UNITS] = "Speed in mph or km/h.",
    [XS_DISPLAY_HUD_FIX] = "Keep the HUD unstretched in widescreen.",
    [XS_DISPLAY_ULTRAWIDE] = "Fill displays wider than 16:9.",
    [XS_GRAPHICS_BLOOM] = "How strong the glow is. 100% is the original.",
    [XS_GRAPHICS_MOTION_BLUR] = "How strong the blur is. 100% is the original.",
    [XS_GRAPHICS_CRASH_60FPS] = "Keep crash cameras at 60 fps. Needs a fast machine.",
    [XS_GRAPHICS_SPLIT_60FPS] = "Split screen at 60 fps. Needs a fast machine.",
    [XS_GRAPHICS_HIGH_REFRESH] = "Draw at the display's own refresh rate.",
    [XS_AUDIO_SPLIT_MUSIC] = "Play music in split screen too.",
    [XS_GRAPHICS_LOD_BIAS] = "Sharper textures at higher render scales.",
    [XS_GRAPHICS_DITHER] = "Hides bands in smooth gradients such as the sky.",
    [XS_GRAPHICS_VEHICLE_DETAIL] = "How far away cars keep their detailed models.",
    [XS_GRAPHICS_SCENERY_DETAIL] = "How far away scenery keeps its detailed models.",
    [XS_INPUT_GLYPHS] = "Which controller's button pictures the game shows.",
    [XS_AUDIO_LFE_LOWPASS] = "The highest sound sent to the subwoofer.",
    [XS_DISPLAY_PRESENT_TIMING] = "When a finished frame goes to the display.",
    [XS_ADVANCED_PERF_STEPS] = "Mark frames with more than one game step on the graph.",
    [XS_ADVANCED_DIAG_LOG] = "Write a full log, for bug reports.",
    [XS_GRAPHICS_UI_SCALE] = "Sharper menu text, HUD and icons.",
    [XS_INTERFACE_MENU_ENTRY] = "Show these settings in the game's own menu.",
    [XS_AUDIO_CUSTOM_LEVEL] = "Your own music's loudness beside the game's.",
    [XS_DISPLAY_SCORE_BOARD] = "How the score board fades.",
    [XS_DISPLAY_RIVAL_MARKER] = "How far away a rival's marker shows its place.",
    [XS_AUDIO_MENU_SOUNDS] = "This menu clicks with the game's own sounds.",
    [XS_GRAPHICS_HDR] = "Brighter highlights on an HDR display.",
    [XS_GRAPHICS_HDR_PEAK] = "The brightest the display can show.",
    [XS_GRAPHICS_HDR_PAPER] = "How bright ordinary white is.",
    [XS_GRAPHICS_HDR_HUD] = "How bright the HUD and the menus are.",
    [XS_GRAPHICS_HDR_SHADOWS] = "Deepens the dark parts. 1.00 is the original.",
    [XS_GRAPHICS_HDR_HIGHLIGHTS] = "Strengthens lamps, sparks and flames.",
    [XS_GRAPHICS_HDR_DECODE] = "How the game's colours become light.",
    [XS_DISPLAY_FRAME_PACING] = "Quickest response, or the smoothest motion.",
    [XS_GAME_RACE_CLOCK] = "Real speed on a slow machine, by skipping frames.",
    [XS_AUDIO_CUSTOM_AT_START] = "Start on the custom music you last picked.",
    [XS_GRAPHICS_TEXUP] = "Sharper textures in the world. Uses the graphics card.",
    [XS_GRAPHICS_TEXUP_SCALE] = "How much larger the sharpened textures are.",
    [XS_GRAPHICS_TEXUP_ROADS] = "Sharpen the road surfaces too.",
    [XS_DISPLAY_CRASHNAV_MAP] = "The Crash Nav map's shape in widescreen.",
    [XS_GRAPHICS_TEXUP_PRELOAD] = "Sharpen most textures during the loading screen.",
    [XS_DISPLAY_PICTURES] = "What fills the sides of 4:3 pictures in widescreen.",
    [XS_GRAPHICS_FILMUP] = "Sharper films. Uses the graphics card.",
    [XS_ONLINE_MODE] = "Play over the internet or your own network.",
    [XS_ONLINE_REACTIONS] = "Show other players' quick reactions.",
    [XS_GAME_LANGUAGE] = "The language of text, speech and films.",
    [XS_GRAPHICS_SOFTBODY] = "Cars crumple and bend where they are hit.",
    [XS_AUDIO_HRTF] = "3D sound, best on headphones.",
    [XS_INPUT_BACKGROUND] = "Whether pads work while the window is not in front.",
#if defined(__ANDROID__)
    [XS_INPUT_VIBRATION] = "Where the rumble goes.",
    [XS_INPUT_TOUCH] = "When the on-screen controls show.",
    [XS_INPUT_TOUCH_OPACITY] = "How solid the on-screen controls look.",
    [XS_INPUT_TOUCH_SCALE] = "How large the on-screen controls are.",
    [XS_INPUT_TOUCH_AUTO_GAS] = "The car accelerates by itself.",
#endif
};

/* What only the overlay's part knows: the window's shape, the title's menu
 * sounds and music folder, the presenter (overlay_ui.cpp). */
int xbox_OverlayRowUsable(xs_id id);

static int is_title(xs_id id) { return id >= XS_TITLE_0 && id <= XS_TITLE_LAST; }

xs_id xbox_SettingFind(const char *key)
{
    int i;
    if (key && *key)
        for (i = 0; i < XS_COUNT; i++)
            if (xbox_SettingGet((xs_id)i)->key && !strcmp(xbox_SettingGet((xs_id)i)->key, key))
                return (xs_id)i;
    return XS_COUNT;
}

void xbox_SettingRow(xs_id id, xbox_setting_row *out)
{
    static const xbox_setting_row none = { "", "", 1, XS_FMT_PLAIN, NULL, 0, "" };

    *out = none;
    if ((unsigned)id >= XS_COUNT)
        return;
    if (is_title(id)) {
        const xbox_title_setting *t = xbox_SettingsTitleOf(id);
        if (t) {
            out->label = t->label ? t->label : t->key;
            out->hint = t->hint ? t->hint : "";
            out->names = t->values ? t->names : NULL;
            out->brief = t->brief ? t->brief : "";
        }
        return;
    }
    if (k_rows[id].label)
        *out = k_rows[id];
    out->brief = k_brief[id] ? k_brief[id] : "";
    if (id == XS_INTERFACE_MENU_ENTRY && xbox_SettingsMenuEntryHint())
        out->hint = xbox_SettingsMenuEntryHint();
    /* Off the Steam Deck the watts are somebody else's: the names alone. */
    if (id == XS_POWER_MODE && !recomp_host_is_steam_deck())
        out->names = n_power_plain;
}

int xbox_SettingRowOffered(xs_id id)
{
    if ((unsigned)id >= XS_COUNT || xbox_SettingsHidden(id))
        return 0;
    if (is_title(id))
        return xbox_SettingsTitleOf(id) != NULL;
    switch (id) {
    /* A patch of the title's: only where the title has it. */
    case XS_DISPLAY_HUD_FIX: case XS_DISPLAY_ULTRAWIDE: case XS_DISPLAY_SCORE_BOARD:
    case XS_DISPLAY_RIVAL_MARKER: case XS_DISPLAY_CRASHNAV_MAP: case XS_DISPLAY_PICTURES:
    case XS_GAME_SPEED_UNITS: case XS_GAME_RACE_CLOCK:
    case XS_GRAPHICS_BLOOM: case XS_GRAPHICS_MOTION_BLUR: case XS_GRAPHICS_SOFTBODY:
    case XS_GRAPHICS_CRASH_60FPS: case XS_GRAPHICS_SPLIT_60FPS: case XS_GRAPHICS_HIGH_REFRESH:
    case XS_GRAPHICS_VEHICLE_DETAIL: case XS_GRAPHICS_SCENERY_DETAIL:
    case XS_AUDIO_SPLIT_MUSIC:
        return recomp_patch_enabled(xbox_SettingGet(id)->key) != 0;
    case XS_GAME_LANGUAGE: {
        const unsigned langs = xbox_SettingsLanguages();
        return (langs & (langs - 1)) != 0;       /* more than one on the disc */
    }
    case XS_GRAPHICS_RENDERER: {
        /* The Vulkan path's two renderers; the other backends have one. */
        const char *be = recomp_env(RENV_PB_BACKEND);
        return be && (!strcasecmp(be, "vulkan") || !strcasecmp(be, "vk") || !strcasecmp(be, "native"));
    }
    case XS_GRAPHICS_UI_SCALE:
        return !nv2a_texscale_held();            /* RECOMP_DEBUG=ui_scale_hold=1 */
    case XS_GRAPHICS_TEXUP:
        return nv2a_texup_supported();
    case XS_GRAPHICS_TEXUP_SCALE:
        /* A Steam Deck is offered 2x only: no scale row there. */
        return nv2a_texup_supported() && xbox_SettingValue(XS_GRAPHICS_TEXUP) != 0
               && nv2a_texup_max_scale() > 2;
    case XS_GRAPHICS_TEXUP_ROADS: case XS_GRAPHICS_TEXUP_PRELOAD:
        return nv2a_texup_supported() && xbox_SettingValue(XS_GRAPHICS_TEXUP) != 0;
    case XS_GRAPHICS_FILMUP:
        return nv2a_filmup_supported();
    case XS_GRAPHICS_HDR:
        return nv2a_host_hdr_potential() > 1.0f;
    case XS_GRAPHICS_HDR_PEAK: case XS_GRAPHICS_HDR_PAPER: case XS_GRAPHICS_HDR_HUD:
    case XS_GRAPHICS_HDR_SHADOWS: case XS_GRAPHICS_HDR_HIGHLIGHTS:
        return nv2a_host_hdr_potential() > 1.0f && xbox_SettingValue(XS_GRAPHICS_HDR) != 0;
#if defined(__ANDROID__)
    case XS_DISPLAY_FULLSCREEN: case XS_INPUT_FIRST_PAD: case XS_INPUT_BACKGROUND:
        return 0;                                /* always the whole screen; one player's pads */
#endif
#if !defined(__APPLE__)
    case XS_DISPLAY_PRESENT_TIMING:
        return 0;                                /* the Metal presenter's */
#else
    case XS_DISPLAY_PRESENT_TIMING:
#endif
#if defined(__APPLE__) || defined(__ANDROID__)
    case XS_DISPLAY_FRAME_PACING:
        return 0;                                /* the Vulkan presenter's queue */
#else
    case XS_DISPLAY_FRAME_PACING:
#endif
    case XS_DISPLAY_FIT: case XS_AUDIO_MENU_SOUNDS:
    case XS_AUDIO_CUSTOM_AT_START: case XS_AUDIO_CUSTOM_LEVEL:
        return xbox_OverlayRowUsable(id);
    case XS_AUDIO_FX_LEVEL:
        /* The dry effect sends' level: with a model of the title's effects
         * image they are not dry (apu_gp.h). */
        return !apu_gp_wired();
    case XS_INPUT_CONTROL_SCHEME:
        return xbox_InputControlSchemeOffered();
    default:
        return 1;
    }
}

int xbox_SettingRowInactive(xs_id id)
{
    if ((unsigned)id >= XS_COUNT || xbox_SettingGet(id)->locked)
        return 1;
    /* Custom music at start: no music folder for it to act on. */
    return id == XS_AUDIO_CUSTOM_AT_START && !xbox_SettingsText("audio.custom_music_dir", NULL)[0];
}

/* ── a value's text ────────────────────────────────────────────────── */

static int count(const char *const *list)
{
    int n = 0;
    while (list && list[n])
        n++;
    return n;
}

void xbox_SettingsBaseSizeFn(void (*fn)(int *w, int *h))
{
    nv2a_host_base_size_fn(fn);
}

void xbox_SettingsShownSizeFn(void (*fn)(int *w, int *h))
{
    nv2a_host_shown_size_fn(fn);
}

/* The Vulkan path draws at any size (both its renderers); the others in
 * whole steps. */
static int sizes_drawn(void)
{
    const char *be = recomp_env(RENV_PB_BACKEND);
    return be && (!strcasecmp(be, "vulkan") || !strcasecmp(be, "vk") || !strcasecmp(be, "native"));
}

/* The size a render scale choice draws the picture at; 0 when it is not known
 * (Match screen with no window). In the shape the title starts with next. */
static int scale_size(const char *c, unsigned *w, unsigned *h)
{
    const xs_setting *a = xbox_SettingGet(XS_DISPLAY_ASPECT);
    const int shape = a->value == a->launch ? -1
                    : a->value == 2 ? NV2A_ASPECT_16_10 : a->value == 1 ? NV2A_ASPECT_16_9 : NV2A_ASPECT_FRAME;
    const double f = strtod(c, NULL);
    unsigned bw, bh;

    nv2a_host_base(&bw, &bh);
    if (c[0] && (!c[1] || c[1] == '.')) {               /* a factor */
        *w = (unsigned)(bw * f + 0.5);
        *h = (unsigned)(bh * f + 0.5);
        return 1;
    }
    if (!nv2a_host_size_of(c, shape, w, h))
        return 0;
    if (!sizes_drawn()) {       /* what xbox_enhance_init falls back to: the whole step under it */
        unsigned k = c[0] == 's' ? 1u : *h / 480u;
        k = k < 1u ? 1u : k > 4u ? 4u : k;
        *w = bw * k;
        *h = bh * k;
    }
    return 1;
}

static unsigned scale_off(const xs_setting *s)
{
#if defined(__ANDROID__)
    (void)s;
    return 0;
#else
    unsigned off = 0, w, h, bw, bh;
    int i;

    nv2a_host_base(&bw, &bh);
    for (i = 0; s->choices[i]; i++) {
        const char *c = s->choices[i];
        if (!strcmp(c, "1"))
            continue;                    /* the console's own is always there */
        if (!c[1] ? sizes_drawn()
                  : !sizes_drawn() || !scale_size(c, &w, &h)
                    || (w <= bw && h <= bh))
            off |= 1u << i;
    }
    return off;
#endif
}

void xbox_SettingsBaseSize(int w, int h)
{
    nv2a_host_base_size(w > 0 && h > 0 ? (unsigned)w : 0u, w > 0 && h > 0 ? (unsigned)h : 0u);
}

void xbox_SettingRowValueText(xs_id id, double v, char *out, unsigned n)
{
    const xs_setting *s;
    xbox_setting_row m;

    if (!n)
        return;
    out[0] = 0;
    if ((unsigned)id >= XS_COUNT)
        return;
    s = xbox_SettingGet(id);
    xbox_SettingRow(id, &m);
    switch (s->type) {
    case XS_BOOL:
        snprintf(out, n, "%s", v != 0.0 ? "On" : "Off");
        return;
    case XS_CHOICE: {
        const int i = (int)v, nc = count(s->choices), nn = count(m.names);
        if (m.fmt == XS_FMT_SIZE && i >= 0 && i < nc) {
            const int screen = !strcmp(s->choices[i], "screen");
            unsigned w, h;
            if (!scale_size(s->choices[i], &w, &h))
                snprintf(out, n, "%s", screen ? "Match screen" : s->choices[i]);
            else
                snprintf(out, n, screen ? "Match screen (%ux%u)" : "%ux%u", w, h);
            return;
        }
        /* The shown names are the table's choices, one for one; a list that
         * is not (BO-245: the Graphics page's texture row showed "(null)"
         * with another row's names) is said once and the setting's own key
         * is shown. */
        if (m.names && nn != nc) {
            static unsigned char said[XS_COUNT];
            if (!said[id]) {
                said[id] = 1;
                fprintf(stderr, "[OVERLAY] %s: %d names shown for %d choices\n", s->key, nn, nc);
            }
            m.names = NULL;
        }
        if (i < 0 || i >= nc)
            snprintf(out, n, "%g", v);
        else
            snprintf(out, n, "%s", m.names ? m.names[i] : s->choices[i]);
        return;
    }
    default:
        break;
    }
    switch (m.fmt) {
    case XS_FMT_PERCENT:        snprintf(out, n, "%d%%", (int)floor(v * 100.0 + 0.5)); break;
    case XS_FMT_PERCENT_OF_MAX: snprintf(out, n, "%d%%", (int)floor(v / s->max * 100.0 + 0.5)); break;
    case XS_FMT_TIMES:          snprintf(out, n, "%dx", (int)v); break;
    case XS_FMT_SIZE: {
        unsigned w, h;          /* Android's whole steps */
        nv2a_host_base(&w, &h);
        snprintf(out, n, "%ux%u", (unsigned)(w * v + 0.5), (unsigned)(h * v + 0.5));
        break;
    }
    case XS_FMT_NITS:
        /* BO-244: nits on every platform (macOS outputs HDR10 too). */
        if (v > 0.0)
            snprintf(out, n, "%d nits", (int)(v + 0.5));
        else if (id == XS_GRAPHICS_HDR_PEAK) {
            float pk, pw, hw;
            nv2a_host_hdr_levels(&pk, &pw, &hw);
            snprintf(out, n, "Display (%d nits)", (int)(pk + 0.5));
        } else
            snprintf(out, n, "Same as paper white");
        break;
    case XS_FMT_GAIN:
        if (v <= 0.0)
            snprintf(out, n, "Off");
        else if (v == 1.0)
            snprintf(out, n, "%.2f (original)", v);
        else
            snprintf(out, n, "%.2f", v);
        break;
    default:
        snprintf(out, n, "%g", v);
        break;
    }
}

void xbox_SettingRowValue(xs_id id, char *out, unsigned n)
{
    xbox_SettingRowValueText(id, xbox_SettingValue(id), out, n);
}

/* ── changing a value ──────────────────────────────────────────────── */

static unsigned choices_off(xs_id id, const xbox_setting_row *m)
{
    unsigned off = m->disabled;
    if (id == XS_POWER_MODE && xbox_PowerStockHidden(xbox_SettingsHost()))
        off |= 1u;                       /* Maximum: not offered here (BO-75) */
    if (id == XS_GRAPHICS_RENDER_SCALE)
        off |= scale_off(xbox_SettingGet(id));
    if (id == XS_GAME_LANGUAGE)
        off |= ~xbox_SettingsLanguages();       /* not on the title's disc */
    return off;
}

/* HDR's peak and HUD levels: 0 is "the display's" / "same as paper white".
 * The first step up starts from the value in use, a step below the minimum
 * goes back to 0. */
static double hdr_step(xs_id id, const xs_setting *s, double v, double by)
{
    const double lo = id == XS_GRAPHICS_HDR_PEAK ? 200.0 : 80.0;
    float pk, pw, hw;

    nv2a_host_hdr_levels(&pk, &pw, &hw);
    if (v <= 0.0)
        v = by > 0 ? (id == XS_GRAPHICS_HDR_PEAK ? floor(pk / 50.0 + 0.5) * 50.0 : pw) : 0.0;
    else {
        v += by;
        if (v < lo)
            v = 0.0;
    }
    return v > s->max ? s->max : v;
}

int xbox_SettingRowSet(xs_id id, double v)
{
    double was;

    if (xbox_SettingRowInactive(id))
        return 0;
    was = xbox_SettingValue(id);
    xbox_SettingSet(id, v);              /* held to its range and step */
    if (xbox_SettingValue(id) == xbox_SettingGet(id)->def)
        xbox_SettingReset(id);
    return xbox_SettingValue(id) != was;
}

int xbox_SettingRowStep(xs_id id, int dir, int wrap)
{
    return xbox_SettingRowStepSkip(id, dir, wrap, 0);
}

int xbox_SettingRowStepSkip(xs_id id, int dir, int wrap, unsigned skip)
{
    const xs_setting *s;
    xbox_setting_row m;
    double v, was;

    if (!dir || xbox_SettingRowInactive(id))
        return 0;
    dir = dir > 0 ? 1 : -1;
    s = xbox_SettingGet(id);
    xbox_SettingRow(id, &m);
    v = was = s->value;
    switch (s->type) {
    case XS_BOOL:
        v = wrap ? (v == 0.0) : (dir > 0);
        break;
    case XS_CHOICE: {
        const unsigned off = choices_off(id, &m) | skip;
        const int n = count(s->choices);
        int i = (int)v, k;
        for (k = 0; k < n; k++) {
            i += dir;
            if (i < 0 || i >= n) {
                if (!wrap)
                    return 0;
                i = i < 0 ? n - 1 : 0;
            }
            if (!(off & (1u << i)))
                break;
        }
        if (k == n)
            return 0;
        v = i;
        break;
    }
    default:
        if (id == XS_GRAPHICS_HDR_PEAK || id == XS_GRAPHICS_HDR_HUD)
            v = hdr_step(id, s, v, dir * m.step);
        else
            v += dir * m.step;
        break;
    }
    if (v != was && xbox_SettingRowSet(id, v))
        return 1;
    if (wrap && s->type != XS_BOOL && s->type != XS_CHOICE)
        return xbox_SettingRowSet(id, dir > 0 ? s->min : s->max);      /* past the end: round */
    return 0;
}

int xbox_SettingRowValues(xs_id id, double *v, int max)
{
    return xbox_SettingRowValuesSkip(id, 0, v, max);
}

int xbox_SettingRowValuesSkip(xs_id id, unsigned skip, double *v, int max)
{
    const xs_setting *s;
    xbox_setting_row m;
    int n = 0, i, nc;

    if ((unsigned)id >= XS_COUNT)
        return 0;
    s = xbox_SettingGet(id);
    xbox_SettingRow(id, &m);
#define PUT(x) do { if (n < max) v[n] = (x); n++; } while (0)
    if (s->type == XS_BOOL) {
        PUT(0);
        PUT(1);
    } else if (s->type == XS_CHOICE) {
        const unsigned off = choices_off(id, &m) | skip;
        for (i = 0, nc = count(s->choices); i < nc; i++)
            if (!(off & (1u << i)) || i == (int)s->value)
                PUT(i);
    } else if (m.step > 0) {
        for (i = 0; s->min + i * m.step <= s->max + m.step * 1e-6; i++)
            PUT(s->min + i * m.step);
    }
#undef PUT
    return n;
}

/* BO-338: when a change is used. RESTART: read when the game starts (the
 * table's XS_RESTART flag, which also counts for the overlay's Restart row).
 * NEXT RACE: read when a race starts. NEXT START: read at the start, but
 * nothing waits for a restart. */
int xbox_SettingRowWhen(xs_id id)
{
    if ((unsigned)id >= XS_COUNT)
        return XS_WHEN_NOW;
    if (xbox_SettingGet(id)->flags & XS_RESTART)
        return XS_WHEN_RESTART;
    switch (id) {
    case XS_GAME_SPEED_UNITS: case XS_DISPLAY_HUD_FIX: case XS_DISPLAY_ULTRAWIDE:
    case XS_GRAPHICS_SPLIT_60FPS: case XS_AUDIO_SPLIT_MUSIC: case XS_GAME_RACE_CLOCK:
        return XS_WHEN_NEXT_RACE;
    case XS_AUDIO_CUSTOM_AT_START:
        return XS_WHEN_NEXT_START;
    default:
        return XS_WHEN_NOW;
    }
}

int xbox_SettingRowPending(xs_id id)
{
    const int when = xbox_SettingRowWhen(id);
    const xs_setting *s;
    if (when != XS_WHEN_RESTART && when != XS_WHEN_NEXT_START)
        return 0;
    s = xbox_SettingGet(id);
    return s->value != s->launch;
}

/* ── a screen with a Cancel ────────────────────────────────────────── */

void xbox_SettingsEditBegin(xbox_settings_edit *e, const xs_id *ids, int n)
{
    int i;
    e->n = 0;
    for (i = 0; i < n; i++) {
        const xs_setting *s = xbox_SettingGet(ids[i]);
        if (!s)
            continue;
        if (e->n == XS_EDIT_MAX) {
            fprintf(stderr, "[OVERLAY] a settings screen of more than %d rows: Cancel leaves %s as it is\n",
                    XS_EDIT_MAX, s->key);
            continue;
        }
        e->was[e->n].id = ids[i];
        e->was[e->n].value = s->value;
        e->was[e->n].user = s->user;
        e->n++;
    }
}

void xbox_SettingsEditCancel(const xbox_settings_edit *e)
{
    int i;
    for (i = 0; i < e->n; i++) {
        const xs_setting *s = xbox_SettingGet(e->was[i].id);
        if (s->value == e->was[i].value && s->user == e->was[i].user)
            continue;
        if (e->was[i].user || s->def != e->was[i].value)
            xbox_SettingSet(e->was[i].id, e->was[i].value);
        else
            xbox_SettingReset(e->was[i].id);
    }
}
