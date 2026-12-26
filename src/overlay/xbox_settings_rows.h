/*
 * xbox_settings_rows.h - a setting as a menu row: its words, the text of a
 * value, the step to the next one, whether it is offered here.
 *
 * The in-game overlay draws its rows from this, and a title that puts
 * settings in its own options menu reads the same, so a setting's names and
 * rules are written once. A title's row, whole:
 *
 *   xs_id id = xbox_SettingFind("graphics.aa");   // or the XS_ name
 *   if (!xbox_SettingRowOffered(id)) skip it;     // no dead rows
 *   xbox_SettingRow(id, &row);                    // row.label, row.hint
 *   xbox_SettingRowValue(id, text, sizeof text);  // "SMAA"
 *   xbox_SettingRowStep(id, +1, 0);               // right: set and applied
 *   xbox_SettingRowPending(id);                   // say "after a restart"
 *   xbox_SettingsFlush();                         // leaving: settings.toml
 *
 * A screen with a Cancel takes xbox_SettingsEditBegin when it opens and
 * calls xbox_SettingsEditCancel instead of the flush. A title may show its
 * own shorter label; the words here fit the overlay's page, not every font.
 * The title's own settings (xbox_SettingsAddTitle) are rows like the rest.
 *
 * Any call here is fine from the title's thread while the overlay is closed
 * (an open overlay pauses the title). After xbox_SettingsFinish.
 */
#ifndef XBOX_OVERLAY_SETTINGS_ROWS_H
#define XBOX_OVERLAY_SETTINGS_ROWS_H

#include "xbox_settings.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The build has this file: a title that also builds with an older toolkit
 * tests it with __has_include or this. */
#define XBOX_SETTINGS_HAS_ROWS 1

enum { XS_FMT_PLAIN, XS_FMT_PERCENT, XS_FMT_PERCENT_OF_MAX, XS_FMT_TIMES, XS_FMT_GAIN, XS_FMT_NITS, XS_FMT_SIZE };

#define XS_BRIEF_MAX 60               /* characters of a brief, at most */

typedef struct xbox_setting_row {
    const char *label;                /* "Anti-aliasing"; "" for an empty title slot */
    const char *hint;                 /* a sentence or two of help */
    double step;                      /* one press left or right, for a number */
    int fmt;                          /* XS_FMT_*, how a number reads */
    const char *const *names;         /* the choices as shown, or NULL (the setting's own) */
    unsigned disabled;                /* choice bits that cannot be picked */
    const char *brief;                /* the help in one line, for a hint band; a title's may be "" */
} xbox_setting_row;

/* The setting with this key ("graphics.render_scale"), XS_COUNT for none. */
xs_id xbox_SettingFind(const char *key);

void xbox_SettingRow(xs_id id, xbox_setting_row *out);

/* 0: no row. The title hid it (xbox_SettingsHide), the title has no such
 * feature, or this host, build or renderer can't do it. It may change while
 * running (HDR's levels show with HDR on): ask when the screen opens. */
int xbox_SettingRowOffered(xs_id id);

/* 1: shown, but it cannot be changed now (a RECOMP_* variable sets it). */
int xbox_SettingRowInactive(xs_id id);

/* The text of the value now, and of any value ("Off", "1280x960", "75%"). */
void xbox_SettingRowValue(xs_id id, char *out, unsigned n);
void xbox_SettingRowValueText(xs_id id, double v, char *out, unsigned n);

/* The size the title draws its picture at on the console, which
 * graphics.render_scale multiplies: its values read as sizes ("1920x1440").
 * 640x480 until a title says otherwise; one with a video mode of its own
 * (720p) calls this at start and again when that setting changes. A size of
 * 0 puts 640x480 back. */
#define XBOX_SETTINGS_HAS_BASE_SIZE 1
void xbox_SettingsBaseSize(int w, int h);
/* The same for a title whose size follows its settings (Double-S.T.E.A.L.
 * draws 720x480 in widescreen, 640x480 in 4:3): asked each time a size is
 * shown, so it answers from the settings' values now. It wins over the fixed
 * size; NULL takes it away. */
#define XBOX_SETTINGS_HAS_BASE_SIZE_FN 1
void xbox_SettingsBaseSizeFn(void (*fn)(int *w, int *h));
/* The part of the base size the title draws in, when it leaves a border that
 * present.crop = "clip" cuts away (Double-S.T.E.A.L.: 1152x648 of 1280x720,
 * 640x436 of 640x480), in its middle. A size chosen in the Resolution row is then the
 * size of this part. Set before xbox_enhance_init. */
#define XBOX_SETTINGS_HAS_SHOWN_SIZE_FN 1
void xbox_SettingsShownSizeFn(void (*fn)(int *w, int *h));

/* The next value offered here in a direction (-1, +1), set and applied as
 * xbox_SettingSet does. wrap 0 stops at the ends, 1 goes round (a menu with
 * only A). Values this host does not offer are stepped over. 1 when the
 * value changed. */
int xbox_SettingRowStep(xs_id id, int dir, int wrap);

/* The values offered here in order, for a menu that lays its words out
 * ahead: at most `max` into `v`; returns how many there are. */
int xbox_SettingRowValues(xs_id id, double *v, int max);

/* A value by itself, for a menu whose own slider or list says where it
 * landed. A value equal to the default follows the default again (the file
 * forgets it), so a row moved away and back is not pinned; Step ends the
 * same way. 1 when the value changed. */
int xbox_SettingRowSet(xs_id id, double v);

/* A title's menu that leaves some choices out (bit i: choice i); the overlay
 * still offers them. A value set there and left out here keeps its own text
 * (RowValue), is in the list while it is the value, and a step goes from it
 * to the next one shown. */
int xbox_SettingRowStepSkip(xs_id id, int dir, int wrap, unsigned skip);
int xbox_SettingRowValuesSkip(xs_id id, unsigned skip, double *v, int max);

/* When a change is used, and whether one is waiting for it. */
enum { XS_WHEN_NOW, XS_WHEN_RESTART, XS_WHEN_NEXT_RACE, XS_WHEN_NEXT_START };
int xbox_SettingRowWhen(xs_id id);
int xbox_SettingRowPending(xs_id id);

/* A screen with Accept and Cancel. Begin notes the rows' values; Cancel puts
 * them back, applied, and a setting that followed its default follows it
 * again. Accept is xbox_SettingsFlush. */
#define XS_EDIT_MAX 32
typedef struct xbox_settings_edit {
    int n;
    struct { xs_id id; double value; int user; } was[XS_EDIT_MAX];
} xbox_settings_edit;
void xbox_SettingsEditBegin(xbox_settings_edit *e, const xs_id *ids, int n);
void xbox_SettingsEditCancel(const xbox_settings_edit *e);

#ifdef __cplusplus
}
#endif

#endif
