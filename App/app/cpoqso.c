/* Copyright 2026 NR7Y
 * https://github.com/briand
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 *     Unless required by applicable law or agreed to in writing, software
 *     distributed under the License is distributed on an "AS IS" BASIS,
 *     WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 *     See the License for the specific language governing permissions and
 *     limitations under the License.
 */

// QSO drill for code practice

#include <string.h>

#include "app/cpo.h"
#include "app/cpocall.h"
#include "app/cpoqso.h"
#include "app/cpowork.h"
#include "app/cwkeyer.h"
#include "app/cwmacro.h"
#include "app/cwsynth.h"
#include "driver/millis.h"
#include "external/printf/printf.h"
#include "fw_assets.h"
#include "misc.h"
#include "settings.h"

#define OVER_SIZE   96   // your over as decoded, its words split by single spaces
#define SAY_SIZE    200  // what the station sends next
#define TOKENS_MAX  24
#define CALL_SIZE   11   // room for a portable call such as VE3/W1ABC
#define NAME_SIZE   9
#define QTH_SIZE    16
#define PILE_MAX    CW_QSO_PILE_MAX   // a synthesizer voice each, after the sidetone
#define PILE_ALL    ((1u << PILE_MAX) - 1)
#define CALLING_SIZE (2 * CALL_SIZE + 3)   // DE and a call twice

// In 10 ms ticks
#define REPLY_MIN_10MS    20     // the station's reaction time, from 0.2 s...
#define REPLY_SPAN_10MS   40     // ...to 0.6 s, half that on a POTA or contest frequency
#define ANSWER_WAIT_10MS  400    // silence after its call before it calls again
#define CONFIRM_WAIT_10MS 700    // silence after its report before it asks
#define DITDIT_WAIT_10MS  300    // how long it listens for your dit dit
#define NOTICE_10MS       150
#define TAIL_MIN_10MS     40     // the pile calls 0.4 s after the dit dit...
#define TAIL_SPAN_10MS    80     // ...to 1.2 s, half that on a POTA or contest frequency
#define STAGGER_MIN_10MS  20     // in a pile, each caller starts 0.2 s after the one before...
#define STAGGER_SPAN_10MS 40     // ...to 0.6 s, half that on a POTA or contest frequency
#define CAREFUL_PCT       60     // a caller asked for its call again makes it easier to copy
#define LATE_PCT          20     // a caller after the first may hold back to call in the clear...
#define LATE_MIN_10MS     150    // ...1.5 s later...
#define LATE_SPAN_10MS    100    // ...to 2.5 s
#define SPREAD_10HZ       30     // callers spread up to 300 Hz either side of zero beat
#define DRAIN_10MS        2000   // each 20 s waiting through your QSO with another costs a caller patience
#define QUIET_10MS        200    // each 2 s of silence, the band's activity drops a point

// The band's activity, 0-100: how many hear your CQ and call
#define ACTIVITY_START    60
#define ACTIVITY_CQ       15
#define ACTIVITY_QSO      10

// Your QSO rate as the band hears it, 0-255. A logged QSO adds RATE_QSO and a failed
// one takes half that; it fades a point a second for each RATE_QSO it holds. A pile
// earns one caller, and one more for each RATE_QSO: quick QSOs build it up, and
// slow ones and silence let it fade.
#define RATE_QSO          64
#define RATE_MAX          255
#define BONUS_PCT         35     // a chance of one caller more than earned

typedef enum {
	QSO_IDLE = 0,   // waiting for a CQ
	QSO_ANSWER,     // it has called you, and waits for you to come back to it
	QSO_CONFIRM,    // it has sent its report, and waits for yours back and 73
	QSO_DITDIT,     // it has signed, and listens for your dit dit
	QSO_DONE,       // over, logged or not, and waiting for a CQ
} CPO_QsoState_t;

typedef enum {
	NOTICE_DOUBLED = 0,
	NOTICE_OP,
	NOTICE_NO_CALL,
	NOTICE_LEFT,
	NOTICE_LOGGED,
	NOTICE_NOT_LOGGED,
	NOTICE_HINT,    // how to start, not a notice of its own
} CPO_QsoNotice_t;

// Each notice's text, taking your call or the one logged
static const char NOTICES[][CPO_QSO_LINE_SIZE] FW_ASSET = {
	[NOTICE_DOUBLED]    = "Doubled: unheard",
	[NOTICE_OP]         = "Op %s",
	[NOTICE_NO_CALL]    = "DE your call?",
	[NOTICE_LEFT]       = "No callers left",
	[NOTICE_LOGGED]     = "Logged %s",
	[NOTICE_NOT_LOGGED] = "Not logged",
	[NOTICE_HINT]       = "CQ DE your call K",
};

// What an over said, as far as the station cares
typedef struct {
	const char *de;          // the callsign after DE
	const char *other;       // the first callsign that isn't yours
	const char *op;          // your name, after NAME or OP
	const char *greet;       // GM, GA, GE or GD
	const char *end;         // K, KN or BK at the end, to answer in kind
	uint32_t said;           // SAID_ bits
	uint8_t best[PILE_MAX];  // each caller: edit distance from its call to your nearest callsign, 0xFF for none
	uint8_t partial;         // the callers whose call holds part of one you sent: K7?, XYZ?, 7XY
} CPO_QsoOver_t;

// What it says, in the firmware assets (external flash): read through PickFrom and
// FW_ASSETS_ReadStr only, never directly. Without the assets they read as empty, and
// it says nothing for them.

// Lists it picks one item of at random, split by |: repeat an item to favor it, and an
// empty one says nothing. The first ten are US QTHs, by call area.
typedef enum {
	LIST_US_QTH = 0,
	LIST_RST = LIST_US_QTH + 10,
	LIST_CHAT,                  // its six, said in order
	LIST_RIG,
	LIST_CHAT_ANT,
	LIST_ANT,
	LIST_CHAT_WX,
	LIST_WX,
	LIST_QTH,
	LIST_TU,
	LIST_PSE_QRS,
	LIST_UR_RST,
	LIST_NAME,
	LIST_OVER,
	LIST_ROGER,
	LIST_GREET,
	LIST_OM,
	LIST_TNX_RPT,
	LIST_TNX_CALL,
	LIST_BREAK,
	LIST_HW,
	LIST_TURN,
	LIST_DITDIT,
	LIST_BYE_BRIEF,
	LIST_ROGER_73,
	LIST_ROGER_ONLY,
	LIST_TNX_QSO,
	LIST_73,
	LIST_SIGN_OFF,
	LIST_COUNT,
} CPO_QsoList_t;

#define LIST_SIZE 56   // the longest, with its NUL

static const char LISTS[LIST_COUNT][LIST_SIZE] FW_ASSET = {
	[LIST_US_QTH + 0] = "DENVER CO|ST PAUL MN|OMAHA NE|WICHITA KS",
	[LIST_US_QTH + 1] = "BOSTON MA|PORTLAND ME|HARTFORD CT|BURLINGTON VT",
	[LIST_US_QTH + 2] = "ALBANY NY|BUFFALO NY|TRENTON NJ",
	[LIST_US_QTH + 3] = "PITTSBURGH PA|ERIE PA|BALTIMORE MD|DOVER DE",
	[LIST_US_QTH + 4] = "ATLANTA GA|RALEIGH NC|NASHVILLE TN|TAMPA FL|RICHMOND VA",
	[LIST_US_QTH + 5] = "AUSTIN TX|TULSA OK|LITTLE ROCK AR|SANTA FE NM",
	[LIST_US_QTH + 6] = "FRESNO CA|SAN DIEGO CA|SACRAMENTO CA",
	[LIST_US_QTH + 7] = "BOISE ID|SEATTLE WA|TUCSON AZ|RENO NV|BOZEMAN MT",
	[LIST_US_QTH + 8] = "DAYTON OH|DETROIT MI|CHARLESTON WV",
	[LIST_US_QTH + 9] = "MADISON WI|PEORIA IL|GARY IN",
	[LIST_RST]        = "599|589|579|579|569|559|559|549|449|459",
	[LIST_CHAT]       = "= RIG",
	[LIST_RIG]        = "IC7300|K3|FT991|KX2|TS590|FTDX10|IC705|HOMEBREW",
	[LIST_CHAT_ANT]   = "ES ANT",
	[LIST_ANT]        = "DIPOLE|VERTICAL|YAGI|EFHW|LOOP|G5RV|HEXBEAM",
	[LIST_CHAT_WX]    = "= WX",
	[LIST_WX]         = "SUNNY|CLOUDY|RAIN|SNOW|WINDY|FOGGY",
	[LIST_QTH]        = "QTH",
	[LIST_TU]         = "TU",
	[LIST_PSE_QRS]    = "PSE QRS",
	[LIST_UR_RST]     = "UR RST|UR|RST",
	[LIST_NAME]       = "NAME|OP|NAME HR",
	[LIST_OVER]       = "(|(|K|\x02",
	[LIST_ROGER]      = "R R|R|",
	[LIST_GREET]      = "GM|GA|GE|",
	[LIST_OM]         = "OM|",
	[LIST_TNX_RPT]    = "TNX FER CALL|TNX FER RPT|TU FER CALL",
	[LIST_TNX_CALL]   = "TNX FER CALL|TU FER CALL",
	[LIST_BREAK]      = "=|",
	[LIST_HW]         = "HW?|HW CPY?|=",
	[LIST_TURN]       = "(|K|\x02",
	[LIST_DITDIT]     = "EE|E E|73 EE|TU EE",
	[LIST_BYE_BRIEF]  = "73 EE|TU 73 EE|TU EE|73 TU EE|E E",
	[LIST_ROGER_73]   = "R R|R|R R TU",
	[LIST_ROGER_ONLY] = "R",
	[LIST_TNX_QSO]    = "TNX FER QSO|TNX FER FB QSO|TU FER QSO|FB",
	[LIST_73]         = "73 GL|73 ES GL|73 CUL|HPE CUAGN 73|GL 73",
	[LIST_SIGN_OFF]   = "EE|E E|TU EE|EE",
};

static const char NAMES[][6] FW_ASSET = {
	"BOB", "JIM", "TOM", "BILL", "JOHN", "MIKE", "DAVE", "ED", "AL", "JOE",
	"DON", "KEN", "RON", "RICK", "STEVE", "GARY", "PAUL", "MARK", "DAN", "PETE",
	"SAM", "ANN", "SUE", "LIZ", "KAY", "DEB", "JAN", "PAT", "HANK", "BUD",
	"WALT", "FRED", "HAL", "GUS", "LOU", "ART", "RAY", "NED", "TED", "CHUCK",
};

// By prefix, in the order of cpocall.c's DX_PREFIXES
static const char DX_QTH[][11] FW_ASSET = {
	"TORONTO ON", "OTTAWA ON", "LONDON", "LEEDS", "MUNICH", "BERLIN",
	"LYON", "ROME", "MADRID", "TOKYO", "OSAKA", "SYDNEY",
	"AUCKLAND", "SAO PAULO", "CORDOBA", "BRUSSELS", "UTRECHT", "HELSINKI",
	"STOCKHOLM", "OSLO", "PRAGUE", "WARSAW", "BUDAPEST", "BUCHAREST",
	"MOSCOW", "ZAGREB", "LJUBLJANA", "DUBLIN",
};

static const char DIFFICULTY_NAMES[CW_QSO_DIFFICULTIES][8] = {"Easy", "Medium", "Hard"};

// What each difficulty puts on the air. Each station rolls its own within these.
typedef struct {
	uint8_t wpm_down;        // WPM under yours at the slowest...
	uint8_t wpm_up;          // ...and over at the fastest
	uint8_t spacing_pct;     // chance it spaces its characters out (Farnsworth)
	uint8_t level_db;        // dB under full level at the strongest...
	uint8_t level_span_db;   // ...and how much weaker it can be
	uint8_t qsb_pct;         // chance it fades
	uint8_t qsb_db;          // as deep as this at most
	uint8_t pitch_spread;    // 10s of Hz either side of zero beat
	uint8_t hand_pct;        // chance of a bug, straight key or cootie over a keyer
	uint8_t chirp_pct;
	uint8_t tail_pct;        // chance a newcomer calls straight after the dit dit
	uint8_t sep_10hz;        // callers at least this far apart in pitch, 10s of Hz; 0 brings zero-beaters
	uint8_t lid_pct;         // chance a caller calls over whoever you come back to
	uint8_t patience;        // unanswered calls a caller makes before it leaves, at least; up to 3 more
} CPO_QsoDifficulty_t;

static const CPO_QsoDifficulty_t DIFFICULTY[CW_QSO_DIFFICULTIES] = {
	{ 4,  1, 30,  0,  6, 15,  6,  3, 10,  0, 20, 12,  0, 5 },   // easy: strong, about your speed or slower, clean keyers
	{ 6,  5, 20,  0, 18, 40, 12,  6, 40, 10, 35,  6, 10, 4 },   // medium
	{ 8, 10, 15,  4, 24, 70, 20, 15, 70, 25, 50,  0, 25, 3 },   // hard: some loud, many down near the noise
};

// A station on frequency: calling you, waiting its turn, or the one you're working.
// Its personality is rolled when it comes on.
typedef struct {
	char call[CALL_SIZE];
	char calling[CALLING_SIZE];   // what it sends calling you, unchanged until sent
	int8_t dx;               // its DX prefix, for its QTH; -1 for a US call
	uint8_t wpm;
	uint8_t eff;             // the speed its characters are spaced for, 0 for its own (Farnsworth)
	int16_t pitch;           // Hz off your sidetone
	uint8_t level_db;        // under full level
	uint8_t qsb_db;          // how deep it fades, 0 for not at all
	uint16_t qsb_10ms;       // and how slowly
	uint16_t qsb_at;
	uint16_t call_10ms;      // until it calls, 0 for no call coming
	uint8_t patience;        // unanswered calls, or 20 s waits through another's QSO, before it leaves
	uint8_t slot;            // its place in the pile
	bool on;
	bool qsk;                // it stops when you break in, and hears you
	bool talker;             // it ragchews whatever you send
	bool lid;                // it calls over whoever you come back to
} CPO_QsoStation_t;

// What outlives the workspace, through a save and from one visit to the next
static struct {
	uint8_t activity;
	uint8_t rate;
	char my[CALL_SIZE];        // your call, from your last CQ
} kept;

// The rest of the drill's state, in practice's workspace: see cpowork.h. One struct, with
// the bytes first, so the code reaches all of it off one address, in short instructions.
static struct {
	CPO_QsoState_t state;
	CPO_QsoState_t after;      // the state once the station has done sending
	bool reply_due;            // what it says next is ready, and waits out its reaction time
	bool speaking;
	bool prompted;             // it has already asked once while waiting on your report
	bool quick;                // a POTA, SOTA, contest or field day CQ: it answers fast
	bool brief;                // you answered without name or QTH: it keeps to RST and state
	bool cut;                  // it sends its report in cut numbers
	uint8_t missed;            // the callers that were sending over your over
	uint8_t quiet_10ms;
	uint8_t rate_10ms;
	uint8_t over_len;
	bool over_heard;           // the over has been acted on; more keying adds to it
	bool word_done;            // a prosign ended the word: the next character starts one
	uint8_t tok_count;
	uint8_t say_len;
	CPO_QsoNotice_t notice;
	uint8_t notice_10ms;

	uint16_t reply_10ms;
	uint16_t wait_10ms;        // silence in a waiting state
	uint16_t tail_10ms;        // after a QSO, the silence before the pile calls
	uint16_t drain_10ms;

	CPO_QsoStation_t *st;      // the station you're working, NULL until you come back to one
	uint32_t last_char_ms;

	char end[3];               // how you ended your over: K, KN, BK or nothing
	char greet[3];
	char rst[4];               // its report to you
	char name[NAME_SIZE];      // the worked station's
	char qth[QTH_SIZE];
	char op[NAME_SIZE];        // your name, if you sent it
	char logged[CALL_SIZE];    // the call a "Logged" notice names, kept: the station
	                           // has gone, and its slot may take a newcomer
	char over[OVER_SIZE];
	char say[SAY_SIZE];
	const char *tok[TOKENS_MAX];
	CPO_QsoStation_t pile[PILE_MAX];   // on station i + 1's synthesizer voice
} s CPO_WORKSPACE;

#define VOICE(st) (CWSYNTH_STATION + (st)->slot)
#define BIT(st)   (1u << (st)->slot)

// QSOs logged (the station signed) and failed (it left, gave up on you, or you left it)
uint16_t gCW_CpoQsoLogged = 0;
uint16_t gCW_CpoQsoFailed = 0;

static uint32_t Rnd(uint32_t n)
{
	return CPO_Call_Rand() % n;
}

// True pct times in a hundred
static bool Chance(uint8_t pct)
{
	return Rnd(100) < pct;
}

static bool Is(const char *a, const char *b)
{
	return strcmp(a, b) == 0;
}

// How OneOf matches a word against its list
enum { WORD = 1, PREFIX, WITHIN };

// t is one of the words in list (split by |), starts with one, or holds one within it
static bool OneOf(const char *t, const char *list, uint8_t how)
{
	char item[8];

	for (;;) {
		unsigned len = 0;
		while (*list && *list != '|') {
			item[len++] = *list++;
		}
		item[len] = '\0';
		if (how == WORD ? strcmp(t, item) == 0 : how == PREFIX ? strncmp(t, item, len) == 0
			: strstr(t, item) != NULL) {
			return true;
		}
		if (!*list++) {
			return false;
		}
	}
}

// What a word of your over can be, a bit each. The first ones are its lists in
// SAID_WORDS, in order; Parse works out the rest.
enum {
	SAID_CQ       = 1 << 0,    // CQ, or QRZ between QSOs
	SAID_QRZ      = 1 << 1,
	SAID_SPECIAL  = 1 << 2,    // a CQ for POTA, SOTA, WWFF, a contest...
	SAID_FD       = 1 << 3,    // ...or field day
	SAID_QTH      = 1 << 4,    // you sent QTH
	SAID_QRS      = 1 << 5,    // slower
	SAID_QRQ      = 1 << 6,    // faster
	SAID_CHAT     = 1 << 7,    // RIG, ANT, WX or PWR: you're ragchewing
	SAID_DE       = 1 << 8,
	SAID_NAME     = 1 << 9,
	SAID_NAME_RUN = 1 << 10,   // NAME, perhaps run on to yours
	SAID_IS       = 1 << 11,
	SAID_GREET    = 1 << 12,
	SAID_ASK      = 1 << 13,   // a request to repeat: ?, AGN or PSE RPT
	SAID_RPT      = 1 << 14,
	SAID_PLEASE   = 1 << 15,
	SAID_HW       = 1 << 16,
	SAID_73       = 1 << 17,
	SAID_SIGN     = 1 << 18,   // 73 or SK
	SAID_OF_NAME  = 1 << 19,   // what a ? asks about
	SAID_OF_RST   = 1 << 20,

	SAID_ASK_NAME = 1 << 21,
	SAID_ASK_QTH  = 1 << 22,
	SAID_ASK_RST  = 1 << 23,
	SAID_RST      = 1 << 24,   // you sent a report
	SAID_RST_599  = 1 << 25,   // ...a contest one, 599 or 5NN
	SAID_CUT      = 1 << 26,   // ...in cut numbers
	SAID_DITDIT   = 1 << 27,   // it ends in EE or E E
};

// Each list behind the way OneOf matches it
static const char SAID_WORDS[] =
	"\2CQ\0" "\1QRZ\0" "\3POTA|SOTA|WWFF|TEST\0" "\1FD\0" "\2QTH\0" "\2QRS\0" "\2QRQ\0"
	"\1RIG|ANT|WX|PWR\0" "\2DE\0" "\1NAME|OP|NM\0" "\2NAME\0" "\1IS|HR\0" "\1GM|GA|GE|GD\0"
	"\2AGN\0" "\1RPT\0" "\1PSE|PLS\0" "\2HW\0" "\00373\0" "\1SK\0" "\2NAME|OP\0" "\2RST\0";

static uint32_t Words(const char *t)
{
	uint32_t said = 0, bit = 1;

	for (const char *w = SAID_WORDS; *w; w += strlen(w) + 1, bit <<= 1) {
		if (OneOf(t, w + 1, *w)) {
			said |= bit;
		}
	}
	return said;
}

// One item of a list, at random, into out
static void PickFrom(unsigned list, char *out, unsigned size)
{
	char text[LIST_SIZE];
	const char *item = text;
	unsigned count = 1, i = 0;

	FW_ASSETS_STRCPY(text, LISTS, list);
	for (const char *c = text; *c; c++) {
		count += (*c == '|');
	}
	for (count = Rnd(count); count; count--) {
		item = strchr(item, '|') + 1;
	}
	while (item[i] && item[i] != '|' && i + 1 < size) {
		out[i] = item[i];
		i++;
	}
	out[i] = '\0';
}

static void Notice(CPO_QsoNotice_t notice)
{
	s.notice = notice;
	s.notice_10ms = NOTICE_10MS;
	gUpdateDisplay = true;
}

// ---- what the station sends ----

static void SayStart(void)
{
	s.say_len = 0;
	s.say[0] = '\0';
}

static void Say(const char *words)
{
	const uint8_t n = strlen(words);

	if (n == 0 || s.say_len + n + 2 > SAY_SIZE) {
		return;
	}
	if (s.say_len) {
		s.say[s.say_len++] = ' ';
	}
	memcpy(s.say + s.say_len, words, n + 1);
	s.say_len += n;
}

static void SayTwice(const char *words)
{
	Say(words);
	Say(words);
}

static void SayOneOf(CPO_QsoList_t list)
{
	char words[20];
	PickFrom(list, words, sizeof(words));
	Say(words);
}

// Words, or if there are none, one of a list
static void SayOr(const char *words, CPO_QsoList_t list)
{
	if (words[0]) {
		Say(words);
	} else {
		SayOneOf(list);
	}
}

static void SayRst(void)
{
	char rst[4];

	strcpy(rst, s.rst);
	if (s.cut) {
		// cut numbers: 9 as N
		for (char *c = rst; *c; c++) {
			if (*c == '9') {
				*c = 'N';
			}
		}
	}
	if (!s.brief) {
		SayOneOf(LIST_UR_RST);
	}
	SayTwice(rst);
}

// The two-letter state or province ending its QTH, if it has one
static bool State(char out[3])
{
	const char *gap = strrchr(s.qth, ' ');

	if (!gap || strlen(gap + 1) != 2) {
		return false;
	}
	strcpy(out, gap + 1);
	return true;
}

// BK and KN go out as prosigns, run together, as most send them
static void SayEnd(const char *end)
{
	Say(Is(end, "BK") ? "\x02" : Is(end, "KN") ? "(" : end);
}

static void SayName(void)
{
	SayOneOf(LIST_NAME);
	SayTwice(s.name);
}

static void SayQth(bool twice)
{
	SayOneOf(LIST_QTH);
	Say(s.qth);
	if (twice) {
		Say(s.qth);
	}
}

static void SayChat(void)
{
	char temp[5];

	for (unsigned list = LIST_CHAT; list <= LIST_WX; list++) {
		SayOneOf(list);
	}
	sprintf_(temp, "%uF", 20 + (unsigned)Rnd(76));
	Say(temp);
}

// Your call DE its call
static void SayCalls(void)
{
	Say(kept.my);
	Say("DE");
	Say(s.st->call);
}

static void SayOver(void)
{
	SayCalls();
	if (s.end[0]) {
		SayEnd(s.end);
	} else {
		SayOneOf(LIST_OVER);
	}
}

// A wait from min to min + span, half that on a POTA, SOTA or contest frequency
static uint32_t Pause(uint32_t min, uint32_t span)
{
	const uint32_t wait = min + Rnd(span);
	return s.quick ? wait / 2 : wait;
}

// A station's reaction time
static uint32_t Reaction(void)
{
	return Pause(REPLY_MIN_10MS, REPLY_SPAN_10MS);
}

static void Reply(CPO_QsoState_t after)
{
	s.after = after;
	s.reply_due = true;
	s.reply_10ms = Reaction();
}

// ---- your over ----

static void ClearOver(void)
{
	s.over_len = 0;
	s.over[0] = '\0';
	s.over_heard = false;
	s.word_done = false;
	s.missed = 0;
}

static void AddToOver(char ch)
{
	if (s.over_len + 2 > OVER_SIZE) {
		// full: drop the first word
		char *gap = strchr(s.over, ' ');
		const uint8_t drop = gap ? (uint8_t)(gap - s.over + 1) : s.over_len;
		memmove(s.over, s.over + drop, s.over_len - drop + 1);
		s.over_len -= drop;
	}
	s.over[s.over_len++] = ch;
	s.over[s.over_len] = '\0';
}

static bool IsRst(const char *t)
{
	if (strlen(t) != 3 || t[0] < '1' || t[0] > '5') {
		return false;
	}
	while (*++t) {
		if ((*t < '1' || *t > '9') && *t != 'N') {
			return false;
		}
	}
	return true;
}

// A callsign: letters and digits, its longest part between any /s ending in a letter
// with a digit inside that has a letter before it, as K7XYZ, 2E0ABC, 9A1AB, W1ABC/P or
// VE3/W1ABC have, and 5NN, UR599, 73 and 73EE don't
static bool IsCall(const char *t)
{
	const char *home = t, *part = t;
	size_t home_len = 0;

	if (strlen(t) < 3 || strlen(t) >= CALL_SIZE) {
		return false;
	}
	for (const char *c = t; ; c++) {
		if (*c == '/' || *c == '\0') {
			if ((size_t)(c - part) > home_len) {
				home = part;
				home_len = c - part;
			}
			if (*c == '\0') {
				break;
			}
			part = c + 1;
		} else if ((*c < 'A' || *c > 'Z') && (*c < '0' || *c > '9')) {
			return false;
		}
	}
	if (home_len < 3 || home[home_len - 1] < 'A') {
		return false;
	}
	bool letter = home[0] >= 'A';
	for (size_t i = 1; i + 1 < home_len; i++) {
		if (home[i] >= 'A') {
			letter = true;
		} else if (letter) {
			return true;
		}
	}
	return false;
}

static bool EndsWith(const char *t, const char *word)
{
	const size_t n = strlen(t), w = strlen(word);
	return n >= w && strcmp(t + n - w, word) == 0;
}

// A report alone, or run on to the word before it as many key it: 599, UR599,
// TU5NN, RST579, 5NN5NN
static bool HasRst(const char *t)
{
	const size_t n = strlen(t);
	char head[4];

	if (n < 3 || n > 6 || !IsRst(t + n - 3)) {
		return false;
	}
	memcpy(head, t, n - 3);
	head[n - 3] = '\0';
	return n == 3 || IsRst(head) || OneOf(head, "UR|RST|TU|R|RR|GM|GA|GE|BK|FB", WORD);
}

// K, KN or BK ending an over, alone or run on to the word before it (BOSTONKN), but
// not a callsign that happens to end that way
static const char *EndMark(const char *last)
{
	if (Is(last, "K")) {
		return "K";
	}
	if (IsCall(last)) {
		return NULL;
	}
	return EndsWith(last, "KN") ? "KN" : EndsWith(last, "BK") ? "BK" : NULL;
}

// Words i to i + count - 1 run together into out, if that makes a callsign: a call
// keyed with a gap in it, as K7X YZ or W1 ABC
static const char *Join(uint8_t i, uint8_t count, char out[CALL_SIZE])
{
	size_t len = 0;

	if (i + count > s.tok_count) {
		return NULL;
	}
	while (count--) {
		for (const char *c = s.tok[i++]; *c; c++) {
			if (len >= CALL_SIZE - 1) {
				return NULL;
			}
			out[len++] = *c;
		}
	}
	out[len] = '\0';
	return (len >= 4 && IsCall(out)) ? out : NULL;
}

static bool IsName(const char *t)
{
	const size_t n = strlen(t);

	if (n < 2 || n >= NAME_SIZE || (Words(t) & SAID_IS)) {
		return false;
	}
	for (; *t; t++) {
		if (*t < 'A' || *t > 'Z') {
			return false;
		}
	}
	return true;
}

// Edit distance, for a callsign sent a character or two off
static uint8_t Distance(const char *a, const char *b)
{
	uint8_t row[CALL_SIZE + 1];
	const uint8_t nb = strlen(b);

	for (uint8_t j = 0; j <= nb; j++) {
		row[j] = j;
	}
	for (uint8_t i = 1; *a; a++, i++) {
		uint8_t diag = row[0];
		row[0] = i;
		for (uint8_t j = 1; j <= nb; j++) {
			const uint8_t up = row[j];
			uint8_t d = diag + (*a != b[j - 1]);
			if (up + 1 < d) {
				d = up + 1;
			}
			if (row[j - 1] + 1 < d) {
				d = row[j - 1] + 1;
			}
			row[j] = d;
			diag = up;
		}
	}
	return row[nb];
}

// Splits the over in place; Unsplit puts its spaces back, so more keying can add to it
static void Split(void)
{
	char *p = s.over;

	s.tok_count = 0;
	while (*p && s.tok_count < TOKENS_MAX) {
		s.tok[s.tok_count++] = p;
		p = strchr(p, ' ');
		if (!p) {
			break;
		}
		*p++ = '\0';
	}
}

static void Unsplit(void)
{
	for (uint8_t i = 1; i < s.tok_count; i++) {
		((char *)s.tok[i])[-1] = ' ';
	}
}

// The length of a word a CQ opens with at the start of t, run on to a letter, else 0.
// No call starts with one of them before a letter (Portugal's CQ7ABC is left alone).
static uint8_t LeadWord(const char *t)
{
	for (const char *w = "CQ|QRZ|POTA|SOTA|WWFF|TEST|"; *w; ) {
		const char *bar = strchr(w, '|');
		const uint8_t len = (uint8_t)(bar - w);
		if (strncmp(t, w, len) == 0 && t[len] >= 'A') {
			return len;
		}
		w = bar + 1;
	}
	return 0;
}

static void Parse(CPO_QsoOver_t *o)
{
	static char de_call[CALL_SIZE];   // your call after DE, joined back if keyed with a gap

	memset(o, 0, sizeof(*o));
	memset(o->best, 0xFF, sizeof(o->best));

	for (uint8_t i = 0; i < s.tok_count; i++) {
		const char *t = s.tok[i];
		const char *prev = i ? s.tok[i - 1] : "";
		const char *next = (i + 1 < s.tok_count) ? s.tok[i + 1] : "";
		// The words a CQ opens with count on their own when run on to what follows, so
		// CQDEW1ABC, CQPOTADEW1ABC and CQW1ABC give your call, not CQDEW1ABC
		uint32_t said = 0;
		for (uint8_t len; (len = LeadWord(t)) != 0; t += len) {
			char word[5];
			memcpy(word, t, len);
			word[len] = '\0';
			said |= Words(word);
		}
		const size_t n = strlen(t);
		const bool call = IsCall(t);
		const bool rst = HasRst(t);
		// Words also count run on to others without a word gap: CQCQ, DEW1ABC,
		// NAMEDREW, QTHBOSTON, UR599, 73EE
		said |= Words(t);

		if (said & SAID_QRZ) {
			if (s.state == QSO_IDLE || s.state == QSO_DONE) {
				said |= SAID_CQ;
			} else if (s.state == QSO_ANSWER) {
				said |= SAID_ASK;
			}
		}
		if (said & SAID_DE) {
			if (n > 2) {
				if (IsCall(t + 2)) {
					o->de = t + 2;
				}
			} else if (IsCall(next)) {
				o->de = next;
			} else if (Join(i + 1, 2, de_call)) {
				o->de = de_call;
			}
		}
		if (rst) {
			said |= SAID_RST;
			if (EndsWith(t, "599") || EndsWith(t, "5NN")) {
				said |= SAID_RST_599;
			}
			if (strchr(t, 'N')) {
				said |= SAID_CUT;
			}
		} else if (call) {
			if (!Is(t, kept.my) && !o->other) {
				o->other = t;
			}
		} else if (said & SAID_73) {
			said |= SAID_SIGN;   // also run on to another word
		}
		// a caller's call, as keyed or with a gap or two in it...
		for (uint8_t words = 1; words <= 3; words++) {
			char joined[CALL_SIZE];
			const char *c = (words == 1) ? (call && !rst ? t : NULL) : Join(i, words, joined);
			for (uint8_t k = 0; c && k < PILE_MAX; k++) {
				const uint8_t d = (s.pile[k].on && !Is(c, kept.my)) ? Distance(c, s.pile[k].call) : 0xFF;
				if (d < o->best[k]) {
					o->best[k] = d;
				}
			}
		}
		// ...or part of one: with a ?, as K7? or XYZ?, or with a digit, as 7XY
		const size_t part_len = n - (t[n - 1] == '?');
		if (part_len >= 2 && part_len < CALL_SIZE && (part_len < n || strpbrk(t, "0123456789")) && !rst) {
			char part[CALL_SIZE];
			memcpy(part, t, part_len);
			part[part_len] = '\0';
			for (uint8_t k = 0; k < PILE_MAX; k++) {
				if (s.pile[k].on && strstr(s.pile[k].call, part) && !Is(s.pile[k].call, part)) {
					o->partial |= 1u << k;
				}
			}
		}
		if (said & SAID_NAME) {
			if (Words(next) & SAID_IS) {
				next = (i + 2 < s.tok_count) ? s.tok[i + 2] : "";
			}
			if (IsName(next)) {
				o->op = next;
			}
		} else if ((said & SAID_NAME_RUN) && IsName(t + 4)) {
			o->op = t + 4;
		}
		if (said & SAID_GREET) {
			o->greet = t;
		}
		if ((said & SAID_RPT) && (Words(prev) & SAID_PLEASE)) {
			// RPT on its own is a report, as in TNX FER RPT
			said |= SAID_ASK;
		}

		if (t[n - 1] == '?') {
			if (!(said & SAID_HW)) {
				// a bare ? asks about the word before it
				const uint32_t what = (n == 1) ? Words(prev) : said;
				said |= SAID_ASK;
				if (what & SAID_OF_NAME) {
					said |= SAID_ASK_NAME;
				} else if (what & SAID_QTH) {
					said |= SAID_ASK_QTH;
				} else if (what & SAID_OF_RST) {
					said |= SAID_ASK_RST;
				}
			}
			said &= ~SAID_QTH;   // asking for its, not sending yours
		}
		o->said |= said;
	}

	if (s.tok_count) {
		// how it ends: K, KN or BK, alone or run on (BOSTONKN); dit dit, as EE, E E or 73EE
		const char *last = s.tok[s.tok_count - 1];
		o->end = EndMark(last);
		if ((EndsWith(last, "EE") && !IsCall(last))
			|| (Is(last, "E") && s.tok_count > 1 && EndsWith(s.tok[s.tok_count - 2], "E"))) {
			o->said |= SAID_DITDIT;
		}
	}
}

// ---- the QSO ----

static const CPO_QsoDifficulty_t *Difficulty(void)
{
	return &DIFFICULTY[gEeprom.CW_QSO_DIFFICULTY];
}

static void Busier(uint8_t points)
{
	kept.activity = (kept.activity + points < 100) ? kept.activity + points : 100;
}

static unsigned PileCount(void)
{
	unsigned n = 0;
	for (const CPO_QsoStation_t *st = s.pile; st < s.pile + PILE_MAX; st++) {
		n += st->on;
	}
	return n;
}

static void Leave(CPO_QsoStation_t *st)
{
	st->on = false;
	st->call_10ms = 0;
	CWSYNTH_Cancel(VOICE(st));
}

// A round of waiting on you: false once a caller has run out of patience, and left
static bool Wait(CPO_QsoStation_t *st)
{
	if (st->patience == 0) {
		Leave(st);
		return false;
	}
	st->patience--;
	return true;
}

static bool CallTaken(const CPO_QsoStation_t *st)
{
	if (Is(st->call, kept.my)) {
		return true;
	}
	for (const CPO_QsoStation_t *o = s.pile; o < s.pile + PILE_MAX; o++) {
		if (o != st && o->on && Is(o->call, st->call)) {
			return true;
		}
	}
	return false;
}

// How far a pitch is from the nearest other station on frequency
static int Gap(const CPO_QsoStation_t *st, int pitch)
{
	int gap = 0x7FFF;
	for (const CPO_QsoStation_t *o = s.pile; o < s.pile + PILE_MAX; o++) {
		const int d = (o->pitch > pitch) ? o->pitch - pitch : pitch - o->pitch;
		if (o != st && o->on && d < gap) {
			gap = d;
		}
	}
	return gap;
}

static uint8_t ClampWpm(int wpm)
{
	return (wpm < CW_KEY_WPM_MIN) ? CW_KEY_WPM_MIN : (wpm > CW_KEY_WPM_MAX) ? CW_KEY_WPM_MAX : wpm;
}

// Wider spaces between its characters: a few WPM under its speed, or under what it
// spaced them for already
static void Spaced(CPO_QsoStation_t *st)
{
	const int eff = (st->eff ? st->eff : st->wpm) - 3 - (int)Rnd(3);
	st->eff = (eff > 5) ? eff : 5;
}

// A station comes on frequency to call you, if the pile has room for it, with its own
// call and a personality within what the difficulty allows
static void Arrive(void)
{
	const CPO_QsoDifficulty_t *d = Difficulty();
	CPO_QsoStation_t *st = s.pile;
	unsigned tries = 4;

	while (st->on) {
		st++;
	}
	do {
		st->dx = CPO_Call_Generate(st->call);
	} while (CallTaken(st) && --tries);

	st->wpm = ClampWpm(gEeprom.CW_KEY_WPM + (int)Rnd(d->wpm_down + d->wpm_up + 1u) - d->wpm_down);
	st->eff = 0;
	if (Chance(d->spacing_pct)) {
		Spaced(st);
	}
	// Off zero beat, and in a pile far enough from the others to pick out, unless the
	// difficulty brings zero-beaters: the first pitch clear enough from a random
	// start across the spread, else the clearest
	int pitch = ((int)Rnd(2u * d->pitch_spread + 1u) - d->pitch_spread) * 10;
	int gap = Gap(st, pitch);
	const unsigned from = Rnd(2u * SPREAD_10HZ + 1u);
	for (unsigned i = 0; i <= 2 * SPREAD_10HZ && gap < d->sep_10hz * 10; i++) {
		const int other = ((int)((from + i) % (2 * SPREAD_10HZ + 1)) - SPREAD_10HZ) * 10;
		const int clear = Gap(st, other);
		if (clear > gap) {
			pitch = other;
			gap = clear;
		}
	}
	st->pitch = pitch;
	st->level_db = d->level_db + Rnd(d->level_span_db + 1u);
	st->qsb_db = Chance(d->qsb_pct) ? 4 + Rnd(d->qsb_db - 3u) : 0;
	st->qsb_10ms = 300 + Rnd(900);   // fading over 3 to 12 s
	st->qsb_at = Rnd(st->qsb_10ms);
	// a keyer, plain half the time, else weighted or (above Easy) ragged; or a hand key
	CWSYNTH_SetFist(VOICE(st),
		Chance(d->hand_pct) ? (CWSYNTH_Fist_t)(CWSYNTH_FIST_BUG + Rnd(3))
		: Rnd(2) ? CWSYNTH_FIST_PADDLE
		: (CWSYNTH_Fist_t)(CWSYNTH_FIST_WEIGHTED + Rnd(gEeprom.CW_QSO_DIFFICULTY == CW_QSO_EASY ? 2 : 3)),
		Chance(d->chirp_pct) ? 20 + Rnd(40) : 0);
	st->qsk = Rnd(10) < 3;
	st->talker = Chance(15);
	st->lid = Chance(d->lid_pct);
	st->patience = d->patience + Rnd(4);
	st->call_10ms = 0;
	st->on = true;
}

// Newcomers join until the pile holds what your rate has earned: one, sometimes two,
// from a standing start, up to the pile-up size as you work them quickly
static void Fill(void)
{
	unsigned want = 1 + kept.rate / RATE_QSO + Chance(BONUS_PCT);

	if (want > gEeprom.CW_QSO_PILE) {
		want = gEeprom.CW_QSO_PILE;
	}
	while (PileCount() < want) {
		Arrive();
	}
}

// A caller calls you with its call, times over (0: once or twice, as it likes), in
// at_10ms. One still calling goes on.
static void Call(CPO_QsoStation_t *st, uint8_t times, uint16_t at_10ms)
{
	if (CWSYNTH_IsSending(VOICE(st))) {
		return;
	}
	st->calling[0] = '\0';
	if (!s.quick && Rnd(3) == 0) {
		strcpy(st->calling, "DE ");
	}
	if (!times) {
		times = 1 + Rnd(2);
	}
	while (times--) {
		strcat(st->calling, st->call);
		if (times) {
			strcat(st->calling, " ");
		}
	}
	st->call_10ms = 1 + at_10ms;
}

// How long after one caller the next comes in
static uint32_t Stagger(void)
{
	return Pause(STAGGER_MIN_10MS, STAGGER_SPAN_10MS);
}

// The callers in mask call, and the lids whoever you came back to; the rest stand by.
// They come in, in no set order, one after another a moment apart from the first's
// reaction time, and now and then one holds back to call in the clear once the rest
// are done. A call that may go unanswered costs a caller some patience, and one out of
// it leaves instead; standing by costs nothing. Asked for its call again (careful), a
// caller is hopeful, and often makes it easier to copy from then on: a touch slower,
// or its characters spaced wider.
static void Round(uint8_t mask, uint8_t times, bool careful)
{
	const unsigned from = Rnd(PILE_MAX);
	unsigned at = Reaction();
	unsigned late = 0;
	bool first = true;
	CPO_QsoStation_t *st;

	for (unsigned i = 0; i < PILE_MAX; i++) {
		st = &s.pile[(from + i) % PILE_MAX];
		const bool asked = careful && (mask & BIT(st));
		if (st->on && st != s.st && ((mask & BIT(st)) || st->lid) && (asked || Wait(st))) {
			if (asked && Chance(CAREFUL_PCT)) {
				if (Rnd(2)) {
					st->wpm = (st->wpm > CW_KEY_WPM_MIN + 2) ? st->wpm - 2 - Rnd(2) : CW_KEY_WPM_MIN;
				} else {
					Spaced(st);
				}
			}
			if (!first && Chance(LATE_PCT)) {
				late |= BIT(st);
			} else {
				Call(st, times, at);
				at += Stagger();
				first = false;
			}
		}
	}
	at += LATE_MIN_10MS + Rnd(LATE_SPAN_10MS);
	for (st = s.pile; st < s.pile + PILE_MAX; st++) {
		if (late & BIT(st)) {
			Call(st, times, at);
			at += Stagger();
		}
	}
}

// The QSO is over: logged when the station signed, failed otherwise, with a notice
// saying which. The station goes, and the pile calls once you've been quiet a moment.
// A logged QSO builds your rate, and those who heard it join the pile up to what the
// rate has earned; with none left waiting, an impatient one may call anyway, more
// often (and sooner) on a POTA or contest frequency and the higher your rate.
static void Done(bool logged, CPO_QsoNotice_t notice)
{
	s.speaking = false;
	s.reply_due = false;
	s.state = QSO_DONE;
	uint16_t *const count = logged ? &gCW_CpoQsoLogged : &gCW_CpoQsoFailed;
	if (*count < 999) {
		(*count)++;
	}
	strcpy(s.logged, s.st->call);
	Leave(s.st);
	s.st = NULL;
	Notice(notice);

	if (logged) {
		Busier(ACTIVITY_QSO);
		kept.rate = (kept.rate + RATE_QSO < RATE_MAX) ? kept.rate + RATE_QSO : RATE_MAX;
		if (PileCount() || Chance(Difficulty()->tail_pct * (s.quick ? 2u : 1u) + kept.rate / 4u)) {
			Fill();
		}
	} else {
		kept.rate -= (kept.rate < RATE_QSO / 2) ? kept.rate : RATE_QSO / 2;
	}
	s.tail_10ms = Pause(TAIL_MIN_10MS, TAIL_SPAN_10MS);
	s.wait_10ms = 0;
}

// You came back to a caller with its call: the QSO is with it now
static void Pick(CPO_QsoStation_t *st)
{
	s.st = st;
	st->call_10ms = 0;
	if (st->dx < 0) {
		// Its call area: the last digit, which a portable call's / puts after its home one
		char area = '0';
		for (const char *c = st->call; *c; c++) {
			if (*c >= '0' && *c <= '9') {
				area = *c;
			}
		}
		PickFrom(LIST_US_QTH + (area - '0'), s.qth, sizeof(s.qth));
	} else {
		FW_ASSETS_STRCPY(s.qth, DX_QTH, st->dx);
	}
	FW_ASSETS_STRCPY(s.name, NAMES, Rnd(ARRAY_SIZE(NAMES)));
	PickFrom(LIST_RST, s.rst, sizeof(s.rst));
	s.op[0] = '\0';
	s.greet[0] = '\0';
	s.prompted = false;
	s.drain_10ms = 0;
}

// A station's pitch and level, every tick: off zero beat, down from top by its
// strength, and fading through its QSB, deepest halfway through each cycle
static void UpdateVoice(CPO_QsoStation_t *st, uint32_t top)
{
	uint32_t db = st->level_db;

	if (st->qsb_db) {
		if (++st->qsb_at >= st->qsb_10ms) {
			st->qsb_at = 0;
		}
		const uint32_t half = st->qsb_10ms / 2;
		const uint32_t off_mid = (st->qsb_at > half) ? st->qsb_at - half : half - st->qsb_at;
		db += st->qsb_db - st->qsb_db * off_mid / half;
	}
	while (db--) {
		top = top * 3652u >> 12;   // 1 dB down
	}
	CWSYNTH_SetVoice(VOICE(st), gEeprom.CW_TONE_FREQUENCY * 10 + st->pitch, top);
}

// Ends a QSO under way: logged if the station had signed, else failed
static void Abandon(void)
{
	if (s.st) {
		const bool signed_off = s.state == QSO_DITDIT;
		Done(signed_off, signed_off ? NOTICE_LOGGED : NOTICE_NOT_LOGGED);
	}
}

// A CQ: the more you call, the more hear you. The callers still on frequency call
// again, and newcomers join as the band's activity allows; with nobody, CQ again.
static void HearCq(const CPO_QsoOver_t *o)
{
	const char *mine = o->de ? o->de : o->other;

	Abandon();
	if (mine && !Is(mine, kept.my)) {
		strcpy(kept.my, mine);
		Notice(NOTICE_OP);
	}
	if (!kept.my[0]) {
		Notice(NOTICE_NO_CALL);
		s.state = QSO_IDLE;
		return;
	}

	// Someone comes to an empty frequency as the band's activity allows (30% even when
	// it's dead); how many is down to your rate
	s.quick = (o->said & (SAID_SPECIAL | SAID_FD)) != 0;
	Busier(ACTIVITY_CQ);
	if (PileCount() || Chance(30u + kept.activity * 7u / 10u)) {
		Fill();
	}
	Round(PILE_ALL, s.quick ? 1 : 0, false);
	s.state = PileCount() ? QSO_ANSWER : QSO_IDLE;
}

// You came back to the station with its call: its report
static void HearAnswer(const CPO_QsoOver_t *o)
{
	SayStart();
	// you have its call right: its report
	if (o->op) {
		strcpy(s.op, o->op);
	}
	if (o->greet) {
		strcpy(s.greet, o->greet);
	}
	strcpy(s.end, o->end ? o->end : "");
	// Without your name or QTH it keeps to the exchange, contest and POTA style:
	// a contest report for a contest report, and its cut numbers if you used them
	s.brief = !o->op && !(o->said & SAID_QTH);
	s.cut = (o->said & SAID_CUT) || (!s.brief && Rnd(3) == 0);
	if (s.brief && (o->said & SAID_RST_599)) {
		strcpy(s.rst, "599");
	}
	if (s.brief) {
		// e.g. BK R R TU 5NN 5NN ID ID BK, its state twice for bad conditions
		char state[3];
		if (Is(s.end, "BK")) {
			SayEnd(s.end);
		}
		if (o->said & SAID_RST) {
			SayOneOf(LIST_ROGER);
		}
		Say(s.greet);
		SayOneOf(LIST_TU);
		SayRst();
		if (State(state)) {
			SayTwice(state);
		}
		SayEnd(s.end);
		Reply(QSO_CONFIRM);
		return;
	}
	SayCalls();
	if (o->said & SAID_RST) {
		Say("R");
	}
	SayOr(s.greet, LIST_GREET);
	SayOr(s.op, LIST_OM);
	SayOneOf((o->said & SAID_RST) ? LIST_TNX_RPT : LIST_TNX_CALL);
	SayOneOf(LIST_BREAK);
	const bool name_first = Rnd(2);
	if (name_first) {
		SayName();
	}
	SayRst();
	SayQth(Rnd(2));
	if (!name_first) {
		SayName();
	}
	if ((o->said & SAID_CHAT) || s.st->talker) {
		SayChat();
	}
	if (s.st->wpm + 5 < gEeprom.CW_KEY_WPM) {
		SayOneOf(LIST_PSE_QRS);   // you're too fast for it
	}
	SayOneOf(LIST_HW);
	SayOver();
	Reply(QSO_CONFIRM);
}

// The pile called you. Come back to one with its call and it sends its report while
// the others stand by. Part of a call (K7?, XYZ?, 7XY), or one a character or two
// off, and the callers it could be (the closest) send theirs twice. Asked for, or
// nothing like a call, and they all call again; a call none of them has, once. A
// caller sending over your over didn't hear it.
static void HearPile(const CPO_QsoOver_t *o)
{
	unsigned heard = 0, near = 0, closest = 0xFF;
	CPO_QsoStation_t *st;

	for (st = s.pile; st < s.pile + PILE_MAX; st++) {
		if (st->on && !(s.missed & BIT(st))) {
			heard |= BIT(st);
			if (o->best[st->slot] < closest) {
				closest = o->best[st->slot];
			}
		}
	}
	for (st = s.pile; st < s.pile + PILE_MAX; st++) {
		if (!(heard & BIT(st))) {
			continue;
		}
		const bool nearest = o->best[st->slot] == closest;
		if (nearest && closest == 0) {
			Pick(st);
			Round(0, 1, false);   // the rest stand by, but a lid calls over it
			HearAnswer(o);
			return;
		}
		if ((nearest && closest <= 2) || (o->partial & BIT(st))) {
			near |= BIT(st);
		}
	}
	if (!heard) {
		Notice(NOTICE_DOUBLED);
		return;
	}
	Round(near ? near : heard, near ? 2 : (o->other && !(o->said & SAID_ASK)) ? 1 : 0, near != 0);
	if (!PileCount()) {
		Notice(NOTICE_LEFT);
		s.state = QSO_DONE;
	}
}

static void HearConfirm(const CPO_QsoOver_t *o)
{
	SayStart();

	if (o->said & SAID_ASK) {
		const bool all = !(o->said & (SAID_ASK_NAME | SAID_ASK_QTH | SAID_ASK_RST));
		if (all || (o->said & SAID_ASK_RST)) {
			SayRst();
		}
		if (all || (o->said & SAID_ASK_NAME)) {
			SayName();
		}
		if (all || (o->said & SAID_ASK_QTH)) {
			char state[3];
			if (s.brief && State(state)) {
				SayTwice(state);
			} else {
				SayQth(true);
			}
		}
		if (s.brief || s.end[0]) {
			SayEnd(s.end);
		} else {
			SayOneOf(LIST_TURN);
		}
		Reply(QSO_CONFIRM);
		return;
	}

	if (s.brief) {
		// A short sign: TU or 73 and dit dit, or just yours back
		SayOneOf((o->said & SAID_DITDIT) ? LIST_DITDIT : LIST_BYE_BRIEF);
		Reply((o->said & SAID_DITDIT) ? QSO_DONE : QSO_DITDIT);
		return;
	}

	// It signs, rogering your 73, and ends with dit dit
	SayOneOf((o->said & SAID_SIGN) ? LIST_ROGER_73 : LIST_ROGER_ONLY);
	SayOneOf(LIST_TNX_QSO);
	SayOr(s.op, LIST_OM);
	SayOneOf(LIST_73);
	if (Rnd(2)) {
		SayCalls();
	}
	Say("\x01");
	SayOneOf(LIST_SIGN_OFF);
	Reply((o->said & SAID_DITDIT) ? QSO_DONE : QSO_DITDIT);
}

static void Hear(void)
{
	CPO_QsoOver_t o;

	Split();
	Parse(&o);
	if (o.said & (SAID_QRS | SAID_QRQ)) {
		// they change speed and say it again
		for (CPO_QsoStation_t *st = s.pile; st < s.pile + PILE_MAX; st++) {
			st->wpm = ClampWpm(st->wpm + ((o.said & SAID_QRS) ? -5 : 5));
		}
		o.said |= SAID_ASK;
	}
	if (o.said & SAID_CQ) {
		HearCq(&o);
	} else if (s.state == QSO_ANSWER) {
		HearPile(&o);
	} else if (s.state == QSO_CONFIRM) {
		HearConfirm(&o);
	} else if (s.state == QSO_DITDIT) {
		Done(true, NOTICE_LOGGED);
	}
	Unsplit();
}

// How long a pause ends your over: a few dits after K, KN, BK, SK, AR or a question,
// as an operator copying well comes straight back; a little over a second otherwise
static uint32_t OverGapMs(void)
{
	const uint32_t dit_ms = 1200u / gEeprom.CW_KEY_WPM;
	const char *gap = strrchr(s.over, ' ');
	const char *last = gap ? gap + 1 : s.over;
	const size_t n = strlen(last);
	const bool end = EndMark(last) || OneOf(last, "AR|SK", WORD) || (n && last[n - 1] == '?')
		|| s.state == QSO_DITDIT;
	const uint32_t dits = end ? 4 * dit_ms : 15 * dit_ms;
	const uint32_t floor = end ? 250 : 1200;

	return dits > floor ? dits : floor;
}

static void Reset(void)
{
	for (CPO_QsoStation_t *st = s.pile; st < s.pile + PILE_MAX; st++) {
		Leave(st);
	}
	s.st = NULL;
	s.state = QSO_IDLE;
	s.reply_due = false;
	s.speaking = false;
	ClearOver();
	CW_ClearTxDisplay();
	gUpdateDisplay = true;
}

void CPO_Qso_WorkTaken(void)
{
	for (uint8_t i = 0; i < PILE_MAX; i++) {
		s.pile[i].slot = i;
	}
}

bool CPO_Qso_IsQuiet(void)
{
	return !s.over_len && !s.notice_10ms && !PileCount();
}

void CPO_Qso_Enter(void)
{
	gCW_CpoQsoLogged = 0;
	gCW_CpoQsoFailed = 0;
	s.notice_10ms = 0;
	kept.activity = ACTIVITY_START;
	kept.rate = 0;
	Reset();
}

void CPO_Qso_Exit(void)
{
	Reset();
}

void CPO_Qso_Restart(void)
{
	Abandon();
	Reset();
}

const char *CPO_Qso_DifficultyName(void)
{
	return DIFFICULTY_NAMES[gEeprom.CW_QSO_DIFFICULTY];
}

// A prosign keyed run together reads as its letters, so BK, KN, UR or SK count the
// same however they were keyed; -.--. and .-.-. are KN and AR here, not ( and +
static const char *ProsignWord(char ch)
{
	// each prosign's code, then its letters
	static const char WORDS[] = "\x01" "SK\0" "\x02" "BK\0" "\x03" "KA\0" "\x04" "SN\0" "\x05" "UR\0"
		"\x06" "SOS\0" "(KN\0" "+AR\0" "=BT\0" "&AS";

	for (const char *w = WORDS; w < WORDS + sizeof(WORDS); w += strlen(w) + 1) {
		if (*w == ch) {
			return w + 1;
		}
	}
	return NULL;
}

void CPO_Qso_OnChar(char ch, bool word_gap)
{
	// Callers about to call hold off while you send. One calling as you key stops and
	// listens if it's QSK; otherwise it misses your over.
	for (CPO_QsoStation_t *st = s.pile; st < s.pile + PILE_MAX; st++) {
		st->call_10ms = 0;
		if (st->on && st != s.st && CWSYNTH_IsSending(VOICE(st))) {
			if (st->qsk) {
				CWSYNTH_Cancel(VOICE(st));
			} else {
				s.missed |= BIT(st);
			}
		}
	}
	if (s.speaking) {
		if (!s.st->qsk) {
			// it can't hear you over its own sending
			Notice(NOTICE_DOUBLED);
			return;
		}
		// A QSK station hears you between its own elements: it stops and listens
		CWSYNTH_Cancel(VOICE(s.st));
		s.speaking = false;
		s.state = s.after;
		if (s.state == QSO_DONE) {
			Done(true, NOTICE_LOGGED);
		}
	}
	if (ch == CW_CHAR_UNKNOWN) {
		return;
	}
	// More keying after the pause that ended the over holds the station's reply, and
	// it hears the whole over again
	s.over_heard = false;
	s.reply_due = false;

	// and a word of its own, even with no word gap around it
	const char *prosign = ProsignWord(ch);
	if ((word_gap || s.word_done || prosign) && s.over_len) {
		AddToOver(' ');
	}
	if (prosign) {
		while (*prosign) {
			AddToOver(*prosign++);
		}
	} else {
		AddToOver(ch);
	}
	s.word_done = prosign != NULL;
	s.last_char_ms = millis();
}

void CPO_Qso_Tick10ms(void)
{
	const bool idle = CW_KeyerIsIdle();
	bool busy = false;   // a station sending, or about to call

	if (s.notice_10ms > 0 && --s.notice_10ms == 0) {
		gUpdateDisplay = true;
	}

	// Each station's level comes down as the pile grows, so their calls sum clear of
	// the DAC's limits. A call due goes out once you've stopped sending.
	const uint32_t top = CPO_StationGain() * 2u / (PileCount() + 1u);
	for (CPO_QsoStation_t *st = s.pile; st < s.pile + PILE_MAX; st++) {
		if (!st->on) {
			continue;
		}
		UpdateVoice(st, top);
		if (st->call_10ms && idle && --st->call_10ms == 0) {
			CWSYNTH_Send(VOICE(st), st->calling, st->wpm, st->eff);
		}
		busy |= st->call_10ms || CWSYNTH_IsSending(VOICE(st));
	}

	// Your rate fades, the band thins out while you're quiet, and callers waiting
	// through your QSO with another lose patience
	if (++s.rate_10ms >= 100) {
		s.rate_10ms = 0;
		kept.rate -= (kept.rate + RATE_QSO - 1) / RATE_QSO;
	}
	if (idle && !busy && !s.over_len && !s.reply_due) {
		if (++s.quiet_10ms >= QUIET_10MS) {
			s.quiet_10ms = 0;
			kept.activity -= (kept.activity > 0);
		}
	} else {
		s.quiet_10ms = 0;
	}
	if (s.st && ++s.drain_10ms >= DRAIN_10MS) {
		s.drain_10ms = 0;
		for (CPO_QsoStation_t *st = s.pile; st < s.pile + PILE_MAX; st++) {
			if (st->on && st != s.st) {
				Wait(st);
			}
		}
	}

	if (s.speaking) {
		if (CWSYNTH_IsSending(VOICE(s.st))) {
			return;
		}
		s.speaking = false;
		s.state = s.after;
		s.wait_10ms = 0;
		if (s.state == QSO_DONE) {
			Done(true, NOTICE_LOGGED);
		}
		gUpdateDisplay = true;
		return;
	}

	if (s.over_len && !s.over_heard && idle && millis_since(s.last_char_ms) >= OverGapMs()) {
		s.over_heard = true;
		Hear();
		if (!s.reply_due) {
			ClearOver();
		}
		gUpdateDisplay = true;
	}

	if (s.reply_due) {
		// its reaction time runs while you're quiet
		if (!idle) {
			return;
		}
		if (s.reply_10ms > 0) {
			s.reply_10ms--;
			return;
		}
		s.reply_due = false;
		ClearOver();
		CW_ClearTxDisplay();
		CWSYNTH_Send(VOICE(s.st), s.say, s.st->wpm, s.st->eff);
		s.speaking = CWSYNTH_IsSending(VOICE(s.st));
		if (!s.speaking) {
			s.state = s.after;   // no synthesizer: on as if it had sent
		}
		gUpdateDisplay = true;
		return;
	}

	// Silence while they wait on you. After a QSO the pile calls; unanswered, it calls
	// again, as long as its patience holds.
	if (!idle || s.over_len || busy) {
		s.wait_10ms = 0;
		return;
	}
	s.wait_10ms++;
	if ((s.state == QSO_DONE && PileCount() && s.wait_10ms >= s.tail_10ms)
		|| (s.state == QSO_ANSWER && s.wait_10ms >= ANSWER_WAIT_10MS)) {
		const bool after_qso = s.state == QSO_DONE;
		Round(PILE_ALL, (after_qso && s.quick) ? 1 : 0, false);
		s.state = PileCount() ? QSO_ANSWER : QSO_DONE;
		if (!after_qso && s.state == QSO_DONE) {
			Notice(NOTICE_LEFT);
		}
		gUpdateDisplay = true;
		s.wait_10ms = 0;
	} else if (s.state == QSO_CONFIRM && s.wait_10ms >= CONFIRM_WAIT_10MS) {
		if (s.prompted) {
			Done(false, NOTICE_NOT_LOGGED);
		} else {
			s.prompted = true;
			SayStart();
			Say("?");
			Reply(QSO_CONFIRM);
		}
		s.wait_10ms = 0;
	} else if (s.state == QSO_DITDIT && s.wait_10ms >= DITDIT_WAIT_10MS) {
		Done(true, NOTICE_LOGGED);
	}
}

bool CPO_Qso_GetHint(char out[CPO_QSO_LINE_SIZE])
{
	// Only how to start: the rest goes by ear, as on the air
	if (kept.my[0]) {
		return false;
	}
	FW_ASSETS_STRCPY(out, NOTICES, NOTICE_HINT);
	return true;
}

bool CPO_Qso_GetNotice(char out[CPO_QSO_LINE_SIZE])
{
	if (s.notice_10ms == 0) {
		return false;
	}
	char text[CPO_QSO_LINE_SIZE];
	FW_ASSETS_STRCPY(text, NOTICES, s.notice);
	sprintf_(out, text, (s.notice == NOTICE_OP) ? kept.my : s.logged);
	return true;
}
