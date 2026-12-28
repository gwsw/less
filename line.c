/*
 * Copyright (C) 1984-2026  Mark Nudelman
 *
 * You may distribute under the terms of either the GNU General Public
 * License or the Less License, as specified in the README file.
 *
 * For more information, see the README file.
 */

/*
 * Routines to manipulate the "line buffer".
 * The line buffer holds a line of output as it is being built
 * in preparation for output to the screen.
 */

#include "less.h"
#include "charset.h"
#include "position.h"

#if MSDOS_COMPILER==WIN32C
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#define MAX_PFX_WIDTH (MAX_LINENUM_WIDTH + MAX_STATUSCOL_WIDTH + 1)
static struct {
	char *buf;    /* Buffer which holds the current output line */
	int *attr;    /* Parallel to buf, to hold attributes */
	size_t print; /* Index in buf of first printable char */
	size_t end;   /* Number of chars in buf */
	size_t prev_end; /* Number of chars in buf for previous line */
	char pfx[MAX_PFX_WIDTH]; /* Holds status column and line number */
	int pfx_attr[MAX_PFX_WIDTH];
	size_t pfx_end;  /* Number of chars in pfx */
} linebuf;

/*
 * Buffer of ansi sequences which have been shifted off the left edge 
 * of the screen. 
 */
static struct xbuffer shifted_ansi;

/*
 * Ring buffer of last ansi sequences sent.
 * While sending a line, these will be resent at the end
 * of any highlighted string, to restore text modes.
 * {{ Not ideal, since we don't really know how many to resend. }}
 */
#define NUM_LAST_ANSIS 3
static struct xbuffer last_ansi;
static struct xbuffer last_ansis[NUM_LAST_ANSIS];
static int curr_last_ansi;

static size_t size_linebuf = 0; /* Size of line buffer (and attr buffer) */
static struct ansi_state *line_ansi = NULL;
static lbool ansi_in_line;
static int ff_starts_line;
static int line_mark_attr;
static char line_mark_char; /* Mark letter of a mark in the chars stored in linebuf */
static int cshift;   /* Current left-shift of output line buffer */
public int hshift;   /* Desired left-shift of output line buffer */
public int tabstops[TABSTOP_MAX] = { 0 }; /* Custom tabstops */
public int ntabstops = 1;        /* Number of tabstops */
public int tabdefault = 8;       /* Default repeated tabstops */
public POSITION highest_hilite;  /* Pos of last hilite in file found so far */
static POSITION line_pos;
static POSITION line_contig_pos = NULL_POSITION; /* One after last byte processed */

static int end_column;  /* Printable length, accounting for backspaces, etc. */
static int right_curr;
static int right_column;
static lbool right_in_osc8; /* in_osc8_link at right_curr */
static int overstrike;  /* Next char should overstrike previous char */
static int last_overstrike = AT_NORMAL;
static lbool is_null_line;  /* There is no current line */
static LWCHAR pendc;
static POSITION pendpos;
static constant char *end_ansi_chars;
static constant char *mid_ansi_chars;
static constant char *osc_ansi_chars;
static int osc_ansi_allow_count;
static long *osc_ansi_allow;
static lbool in_osc8_link;
static lbool in_hilite;
static lbool clear_after_line;

static int attr_swidth(int a);
static int attr_ewidth(int a);
static int do_append(LWCHAR ch, constant char *rep, POSITION pos);
static void resend_last_ansi(POSITION pos);
static int store_ansi(LWCHAR ch, constant char *rep, POSITION pos);

extern int sigs;
extern int bs_mode;
extern int proc_backspace;
extern int proc_tab;
extern int proc_return;
extern int linenums;
extern int ctldisp;
extern int twiddle;
extern int status_col;
extern int status_col_width;
extern int linenum_width;
extern int auto_wrap, defer_wrap;
extern lbool narrow_screen;
extern int bo_s_width, bo_e_width;
extern int ul_s_width, ul_e_width;
extern int bl_s_width, bl_e_width;
extern int so_s_width, so_e_width;
extern int sc_width, sc_height;
extern int utf_mode;
extern POSITION start_attnpos;
extern POSITION end_attnpos;
extern LWCHAR rscroll_char;
extern int rscroll_attr;
extern int use_color;
extern int status_line;

static char mbc_buf[MAX_UTF_CHAR_LEN];
static int mbc_buf_len = 0;
static int mbc_buf_index = 0;
static POSITION mbc_pos;
static size_t saved_line_end;
static int saved_end_column;
static lbool saved_in_osc8_link;
static char saved_line_mark_char;

/* Configurable color map */
struct color_map { int attr; char color[12]; };
static struct color_map color_map[] = {
	{ AT_UNDERLINE,            "" },
	{ AT_BOLD,                 "" },
	{ AT_BLINK,                "" },
	{ AT_STANDOUT,             "" },
	{ AT_COLOR_ATTN,           "Wm" },
	{ AT_COLOR_BIN,            "kR" },
	{ AT_COLOR_CTRL,           "kR" },
	{ AT_COLOR_ERROR,          "kY" },
	{ AT_COLOR_LINENUM,        "c*" },
	{ AT_COLOR_MARK,           "Wb" },
	{ AT_COLOR_PROMPT,         "kC" },
	{ AT_COLOR_RSCROLL,        "kc" },
	{ AT_COLOR_HEADER,         "" },
	{ AT_COLOR_SEARCH,         "kG" },
	{ AT_COLOR_TILDE,          "-d" },
	{ AT_COLOR_TARGET,         "-u" },
	{ AT_COLOR_OSC8,           "-u" },
	{ AT_COLOR_SUBSEARCH(1),   "ky" },
	{ AT_COLOR_SUBSEARCH(2),   "wb" },
	{ AT_COLOR_SUBSEARCH(3),   "YM" },
	{ AT_COLOR_SUBSEARCH(4),   "Yr" },
	{ AT_COLOR_SUBSEARCH(5),   "Wc" },
};

/* State while processing an ANSI escape sequence */
struct ansi_state {
	osc8_state ostate; /* State while processing OSC8 sequence */
	unsigned int otype; /* OSC type number */
	unsigned int escs_in_seq; /* Number of ESCs stored in the line buffer */
	lbool in_osc8_link_before; /* Value of in_osc8_link before the sequence */
};

/*
 * Initialize from environment variables.
 */
public void init_line(void)
{
	int ax;
	constant char *s;

	end_ansi_chars = lgetenv("LESSANSIENDCHARS");
	if (isnullenv(end_ansi_chars))
		end_ansi_chars = "m";

	mid_ansi_chars = lgetenv("LESSANSIMIDCHARS");
	if (isnullenv(mid_ansi_chars))
		mid_ansi_chars = "0123456789:;[?!\"'#%()*+ ";

	osc_ansi_chars = lgetenv("LESSANSIOSCCHARS");
	if (isnullenv(osc_ansi_chars))
		osc_ansi_chars = "";

	osc_ansi_allow_count = 0;
	s = lgetenv("LESSANSIOSCALLOW");
	if (!isnullenv(s))
	{
		struct xbuffer xbuf;
		lbool bad = FALSE;
		xbuf_init(&xbuf);
		for (;;)
		{
			long num;
			constant char *es;
			lbool ok;
			s = skipspc(s);
			if (*s == '\0')
				break;
			if (*s == ',')
			{
				/* Ignore empty entry. */
				++s;
				continue;
			}
			num = (long) lstrtoulc(s, &es, 10);
			/* Entry must be a number (that didn't overflow), then a comma or end of string. */
			ok = (es != s && num != -1);
			s = skipspc(es);
			if (*s != ',' && *s != '\0')
				ok = FALSE;
			/* Skip to the next entry. */
			while (*s != '\0' && *s != ',')
				++s;
			if (*s == ',')
				++s;
			if (ok)
			{
				xbuf_add_data(&xbuf, &num, sizeof(num));
				++osc_ansi_allow_count;
			} else
				bad = TRUE;
		}
		osc_ansi_allow = (long *) xbuf.data;
		if (bad)
			error(LM(invalid_number_in_LESSANSIOSCALLOW), NULL_PARG);
	}

	linebuf.buf = (char *) ecalloc(LINEBUF_SIZE, sizeof(char));
	linebuf.attr = (int *) ecalloc(LINEBUF_SIZE, sizeof(int));
	size_linebuf = LINEBUF_SIZE;
	xbuf_init(&shifted_ansi);
	xbuf_init(&last_ansi);
	for (ax = 0;  ax < NUM_LAST_ANSIS;  ax++)
		xbuf_init(&last_ansis[ax]);
	curr_last_ansi = 0;
}

/*
 * Expand the line buffer.
 */
static int expand_linebuf(void)
{
	/* Double the size of the line buffer. */
	size_t new_size = size_linebuf * 2;
	char *new_buf = (char *) calloc(new_size, sizeof(char));
	int *new_attr = (int *) calloc(new_size, sizeof(int));
	if (new_buf == NULL || new_attr == NULL)
	{
		if (new_attr != NULL)
			free(new_attr);
		if (new_buf != NULL)
			free(new_buf);
		return 1;
	}
	/*
	 * We just calloc'd the buffers; copy the old contents.
	 */
	memcpy(new_buf, linebuf.buf, size_linebuf * sizeof(char));
	memcpy(new_attr, linebuf.attr, size_linebuf * sizeof(int));
	free(linebuf.attr);
	free(linebuf.buf);
	linebuf.buf = new_buf;
	linebuf.attr = new_attr;
	size_linebuf = new_size;
	return 0;
}

/*
 * Is a character ASCII?
 */
public lbool is_ascii_char(LWCHAR ch)
{
	return (ch <= 0x7F);
}

/*
 */
static void inc_end_column(int w)
{
	if (end_column > right_column && w > 0)
	{
		right_column = end_column;
		right_curr = (int) linebuf.end;
		right_in_osc8 = in_osc8_link;
	}
	end_column += w;
}

public POSITION line_position(void)
{
	return line_pos;
}

/*
 * Is this byte the next one after the previous byte processed?
 */
public lbool is_line_contig_pos(POSITION pos)
{
	return pos == line_contig_pos;
}

/*
 * Set the position of the next byte to be processed.
 */
public void set_line_contig_pos(POSITION pos)
{
	line_contig_pos = pos;
}

/*
 * Copy any ANSI sequences from line buffer to shifted_ansi.
 */
static void pshift(size_t end)
{
	size_t i;
	for (i = linebuf.print;  i < end;  i++)
		if (linebuf.attr[i] & AT_ANSI)
			xbuf_add_char(&shifted_ansi, linebuf.buf[i]);
}

/*
 * Clear the leading bytes of the line buffer (before linebuf.print).
 */
static void clear_preprint(void)
{
	size_t i;
	for (i = 0;  i < linebuf.print;  i++)
	{
		linebuf.buf[i] = '\0';
		linebuf.attr[i] = 0;
	}
}

/*
 * Free the line_ansi structure.
 */
static void clear_line_ansi(void)
{
	ansi_done(line_ansi);
	line_ansi = NULL;
}

/*
 * Rewind the line buffer.
 */
public void prewind(lbool contig)
{
	int ax;

	xbuf_reset(&shifted_ansi);
	if (line_ansi != NULL)
	{
		/* Drop escape sequence left unfinished by previous line. */
		clear_line_ansi();
	}
	if (contig)
	{
		if (linebuf.prev_end != 0)
			pshift(linebuf.prev_end);
		/* Don't reset in_osc8_link, since we may be in a wrapped OSC 8 sequence. */
	} else
	{
		in_osc8_link = FALSE;
	}
	linebuf.print = 6; /* big enough for longest UTF-8 sequence */
	linebuf.pfx_end = 0;
	clear_preprint();
	linebuf.end = linebuf.print;

	end_column = 0;
	right_curr = 0;
	right_column = 0;
	right_in_osc8 = FALSE;
	cshift = 0;
	overstrike = 0;
	last_overstrike = AT_NORMAL;
	mbc_buf_len = 0;
	is_null_line = FALSE;
	pendc = '\0';
	in_hilite = FALSE;
	ansi_in_line = FALSE;
	ff_starts_line = -1;
	clear_after_line = FALSE;
	line_mark_attr = 0;
	line_mark_char = '\0';
	line_pos = NULL_POSITION;
	xbuf_reset(&last_ansi);
	for (ax = 0;  ax < NUM_LAST_ANSIS;  ax++)
		xbuf_reset(&last_ansis[ax]);
	curr_last_ansi = 0;
}

/*
 * Set a character in the line buffer.
 */
static void set_linebuf(size_t n, char ch, int attr)
{
	if (n >= size_linebuf)
	{
		/*
		 * Won't fit in line buffer.
		 * Try to expand it.
		 */
		if (expand_linebuf())
			return;
	}
	linebuf.buf[n] = ch;
	linebuf.attr[n] = attr;
}

/*
 * Append a character to the line buffer.
 */
static void add_linebuf(char ch, int attr, int w)
{
	set_linebuf(linebuf.end++, ch, attr);
	inc_end_column(w);
}

/*
 * Append a string to the line buffer.
 */
static void addstr_linebuf(constant char *s, int attr, int cw)
{
	for ( ;  *s != '\0';  s++)
		add_linebuf(*s, attr, cw);
}

/*
 * Set a character in the line prefix buffer.
 */
static void set_pfx(size_t n, char ch, int attr)
{
	linebuf.pfx[n] = ch;
	linebuf.pfx_attr[n] = attr;
}

/*
 * Append a character to the line prefix buffer.
 */
static void add_pfx(char ch, int attr)
{
	set_pfx(linebuf.pfx_end++, ch, attr);
}

/*
 * Insert the status column and line number into the line buffer.
 */
public void plinestart(POSITION pos)
{
	LINENUM linenum = 0;

	if (linenums == OPT_ONPLUS)
	{
		/*
		 * Get the line number and put it in the current line.
		 * {{ Note: since find_linenum calls forw_raw_line,
		 *    it may seek in the input file, requiring the caller 
		 *    of plinestart to re-seek if necessary. }}
		 * {{ Since forw_raw_line modifies linebuf, we must
		 *    do this first, before storing anything in linebuf. }}
		 */
		linenum = find_linenum(pos);
	}
	linebuf.pfx_end = 0;
	line_mark_attr = 0;
	line_mark_char = '\0';

	/*
	 * Display a status column if the -J option is set.
	 */
	if (status_col || status_line)
	{
		if (start_attnpos != NULL_POSITION &&
		         pos >= start_attnpos && pos <= end_attnpos)
			line_mark_attr = AT_HILITE|AT_COLOR_ATTN;
		if (status_col)
		{
			while (linebuf.pfx_end < (size_t) status_col_width) /*{{type-issue}}*/
				add_pfx(' ', AT_NORMAL);
		}
	}

	/*
	 * Display the line number at the start of each line
	 * if the -N option is set.
	 */
	if (linenums == OPT_ONPLUS)
	{
		char buf[INT_STRLEN_BOUND(linenum) + 2];
		size_t len;
		size_t i;

		linenum = vlinenum(linenum);
		if (linenum == 0)
			len = 0;
		else
		{
			linenumtoa(linenum, buf, 10);
			len = strlen(buf);
		}
		for (i = 0; i + len < (size_t) linenum_width; i++)
			add_pfx(' ', AT_NORMAL);
		for (i = 0; i < len; i++)
			add_pfx(buf[i], use_color ? AT_COLOR_LINENUM : AT_BOLD);
		add_pfx(' ', AT_NORMAL);
	}
	/* find_linenum or vlinenum may have overwritten pre-print in linebuf. */
	clear_preprint();
	/* Leave room for file content even in a narrow terminal. */
	if (linebuf.pfx_end >= (size_t) sc_width)
		linebuf.pfx_end = 0;
	end_column = (int) linebuf.pfx_end; /*{{type-issue}}*/
}

/*
 * Return the width of the line prefix (status column and line number).
 * {{ Actual line number can be wider than linenum_width. }}
 */
public unsigned line_pfx_width(void)
{
	int width = 0;
	if (status_col)
		width += status_col_width;
	if (linenums == OPT_ONPLUS)
		width += linenum_width + 1;
	return (width >= sc_width) ? 0 : width;
}

/*
 * Shift line left so that the last char is just to the left
 * of the first visible column.
 */
public void pshift_all(void)
{
	pshift(linebuf.end);
	linebuf.end = linebuf.print;
	line_mark_char = '\0'; /* the marked char (if any) was discarded */
	end_column = (int) linebuf.pfx_end; /*{{type-issue}}*/
	line_pos = NULL_POSITION;
	/*
	 * Discard any pending state from the shifted-off chars,
	 * so the new row starts as prewind() would start it.
	 */
	mbc_buf_len = 0;
	pendc = '\0';
	overstrike = 0;
	last_overstrike = AT_NORMAL;
}

/*
 * Return the printing width of the start (enter) sequence
 * for a given character attribute.
 */
static int attr_swidth(int a)
{
	int w = 0;

	a = apply_at_specials(a);

	if (a & AT_UNDERLINE)
		w += ul_s_width;
	if (a & AT_BOLD)
		w += bo_s_width;
	if (a & AT_BLINK)
		w += bl_s_width;
	if (a & AT_STANDOUT)
		w += so_s_width;

	return w;
}

/*
 * Return the printing width of the end (exit) sequence
 * for a given character attribute.
 */
static int attr_ewidth(int a)
{
	int w = 0;

	a = apply_at_specials(a);

	if (a & AT_UNDERLINE)
		w += ul_e_width;
	if (a & AT_BOLD)
		w += bo_e_width;
	if (a & AT_BLINK)
		w += bl_e_width;
	if (a & AT_STANDOUT)
		w += so_e_width;

	return w;
}

/*
 * Return the printing width of a given character and attribute,
 * if the character were added after prev_ch.
 * Adding a character with a given attribute may cause an enter or exit
 * attribute sequence to be inserted, so this must be taken into account.
 */
public int pwidth(LWCHAR ch, int a, LWCHAR prev_ch, int prev_a)
{
	int w;

	if (ch == '\b')
	{
		/*
		 * Backspace moves backwards one or two positions.
		 */
		if (prev_a & (AT_ANSI|AT_BINARY))
			return (int) strlen(prchar('\b')); /*{{type-issue}}*/
		return (utf_mode && is_wide_char(prev_ch)) ? -2 : -1;
	}

	if (!utf_mode || is_ascii_char(ch))
	{
		if (control_char(ch))
		{
			/*
			 * Control characters do unpredictable things,
			 * so we don't even try to guess; say it doesn't move.
			 * This can only happen if the -r flag is in effect.
			 */
			return (0);
		}
	} else
	{
		if (ch == VARSEL_15)
			/* If prev char was double width, make it single width. */
			return (prev_ch != 0 && pwidth(prev_ch, a, 0, 0) == 2) ? -1 : 0;
		if (ch == VARSEL_16)
			/* If prev char was single width, make it double width. */
			return (prev_ch != 0 && pwidth(prev_ch, a, 0, 0) == 1) ? +1 : 0;
		if (is_composing_char(ch) || is_combining_char(prev_ch, ch))
		{
			/*
			 * Composing and combining chars take up no space.
			 *
			 * Some terminals, upon failure to compose a
			 * composing character with the character(s) that
			 * precede(s) it will actually take up one end_column
			 * for the composing character; there isn't much
			 * we could do short of testing the (complex)
			 * composition process ourselves and printing
			 * a binary representation when it fails.
			 */
			return (0);
		}
	}

	/*
	 * Other characters take one or two columns,
	 * plus the width of any attribute enter/exit sequence.
	 */
	w = 1;
	if (is_wide_char(ch))
		w++;
	if (linebuf.end > 0 && !is_at_equiv(linebuf.attr[linebuf.end-1], a))
		w += attr_ewidth(linebuf.attr[linebuf.end-1]);
	if (apply_at_specials(a) != AT_NORMAL &&
	    (linebuf.end == 0 || !is_at_equiv(linebuf.attr[linebuf.end-1], a)))
		w += attr_swidth(a);
	return (w);
}

/*
 * Delete to the previous base character in the line buffer.
 * Return 0 if there is nothing to delete, or -1 if the previous
 * base character is part of an escape sequence or binary char,
 * or if there is no previous base character (only zero-width chars
 * precede the end of the buffer).
 */
static int backc(void)
{
	LWCHAR ch;
	char *p;
	size_t save_end = linebuf.end;
	int save_column = end_column;

	if (linebuf.end == 0)
		return (0);
	p = &linebuf.buf[linebuf.end];
	ch = step_char(&p, -1, linebuf.buf);
	/* Skip back to the next nonzero-width char. */
	while (p > linebuf.buf)
	{
		LWCHAR prev_ch;
		int width;
		linebuf.end = ptr_diff(p, linebuf.buf);
		if ((linebuf.attr[linebuf.end] & (AT_ANSI|AT_BINARY)) ||
		    (linebuf.end < linebuf.print && linebuf.buf[linebuf.end] == '\0'))
		{
			/* Don't overstrike part of an escape sequence or binary char. */
			linebuf.end = save_end;
			end_column = save_column;
			return (-1);
		}
		prev_ch = step_char(&p, -1, linebuf.buf);
		width = pwidth(ch, linebuf.attr[linebuf.end], prev_ch, linebuf.attr[linebuf.end-1]);
		end_column -= width;
		/* {{ right_column? }} */
		if (width > 0)
			break;
		ch = prev_ch;
	}
	return (1);
}

/*
 * Preserve the current position in the line buffer (for word wrapping).
 */
public void savec(void)
{
	saved_line_end = linebuf.end;
	saved_end_column = end_column;
	saved_in_osc8_link = in_osc8_link;
	saved_line_mark_char = line_mark_char;
}

/*
 * Restore the position in the line buffer (start of line for word wrapping).
 */
public void loadc(void)
{
	linebuf.end = saved_line_end;
	end_column = saved_end_column;
	/* savec is called just after appending a space, so no char is pending. */
	pendc = '\0';
	/*
	 * Any OSC 8 sequences after the saved position have just been 
	 * discarded, so restore the link state as of that position.
	 */
	in_osc8_link = saved_in_osc8_link;
	line_mark_char = saved_line_mark_char;
	if (line_ansi != NULL)
	{
		/*
		 * savec is never called inside an escape sequence, so a sequence in
		 * progress started after the saved position and has just been discarded.
		 */
		clear_line_ansi();
	}
}

/*
 * Is a character the end of an ANSI escape sequence?
 */
public lbool is_ansi_end(LWCHAR ch)
{
	if (!is_ascii_char(ch))
		return (FALSE);
	return (ch != 0 && strchr(end_ansi_chars, (char) ch) != NULL);
}

/*
 * Can a char appear in an ANSI escape sequence, before the end char?
 */
public lbool is_ansi_middle(LWCHAR ch)
{
	if (!is_ascii_char(ch))
		return (FALSE);
	if (is_ansi_end(ch))
		return (FALSE);
	return (ch != 0 && strchr(mid_ansi_chars, (char) ch) != NULL);
}

/*
 * Skip past an ANSI escape sequence.
 * pp is initially positioned just after the CSI_START char.
 */
public void skip_ansi(struct ansi_state *pansi, LWCHAR ch, constant char **pp, constant char *limit)
{
	ansi_step(pansi, ch);
	do {
		ch = step_charc(pp, +1, limit);
	} while (*pp < limit && ansi_step(pansi, ch) == ANSI_MID);
	/* Note that we discard final char, for which is_ansi_end is true. */
}

/*
 * Determine if a character starts an ANSI escape sequence.
 * If so, return an ansi_state struct; otherwise return NULL.
 */
public struct ansi_state * ansi_start(LWCHAR ch)
{
	struct ansi_state *pansi;

	if (!IS_CSI_START(ch))
		return NULL;
	pansi = ecalloc(1, sizeof(struct ansi_state));
	pansi->ostate = OSC_START;
	pansi->otype = 0;
	pansi->escs_in_seq = 0;
	return pansi;
}

/*
 * Is a character a valid intro char for an OSC sequence?
 * An intro char is the one immediately after the ESC, usually ']'.
 */
static lbool valid_osc_intro(char ch, lbool content)
{
	constant char *p = strchr(osc_ansi_chars, ch);
	if (p == NULL || *p == '\0')
		return FALSE;
	return (!content || p[1] == '*');
}

/*
 * Is a given number a valid OSC type?
 */
static lbool valid_osc_type(int otype, lbool content)
{
	int i;
	if (!content)
		return TRUE;
	if (otype == 8)
		return TRUE;
	for (i = 0;  i < osc_ansi_allow_count;  i++)
		if (osc_ansi_allow[i] == otype)
			return TRUE;
	return FALSE;
}

/*
 * Is a char a control char that should not appear inside an OS command?
 */
static lbool osc_control_char(LWCHAR ch)
{
	if (utf_mode && !is_ascii_char(ch))
		return (ch >= 0x80 && ch <= 0x9F); /* C1 control */
	return control_char(ch);
}

/*
 * Helper function for ansi_step.
 */
static ansi_state osc_return(struct ansi_state *pansi, osc8_state ostate, ansi_state astate)
{
	pansi->ostate = ostate;
	return astate;
}

/*
 * Determine whether the next char in an ANSI escape sequence
 * ends the sequence.
 */
static ansi_state ansi_step2(struct ansi_state *pansi, LWCHAR ch, lbool content)
{
	/*
	 * Pass thru OS commands. Assume OSC commands do not move the cursor.
	 * A "typed" OSC starts with ESC ] <integer> <semicolon>, followed by an
	 * arbitrary string, and ends with a String Terminator (ESC-backslash or BEL).
	 * An untyped OSC starts with ESC ] or ESC x where x is in osc_ansi_chars,
	 * and ends with ST.
	 * The only typed OSC we actually parse is OSC 8.
	 */
	switch (pansi->ostate)
	{
	case OSC_TYPENUM:
	case OSC8_PARAMS:
	case OSC8_URI:
	case OSC_STRING:
		/*
		 * Don't pass control chars (other than the BEL or ESC that
		 * may start a String Terminator) inside an OS command.
		 */
		if (content && ch != '\7' && ch != ESC && osc_control_char(ch))
			return osc_return(pansi, OSC_END, ANSI_ERR);
		break;
	default:
		break;
	}

	switch (pansi->ostate)
	{
	case OSC_START:
		if (IS_CSI_START(ch))
			/* An 8-bit CSI is a complete CSI introducer. */
			return osc_return(pansi, (ch == CSI) ? OSC_START : OSC_INTRO, ANSI_MID);
		break;
	case OSC_INTRO:
		if (ch == ']')
			return osc_return(pansi, OSC_TYPENUM, ANSI_MID);
		if (is_ascii_char(ch) && valid_osc_intro((char) ch, content))
			return osc_return(pansi, OSC_STRING, ANSI_MID);
		if (IS_CSI_START(ch))
			return osc_return(pansi, (ch == CSI) ? OSC_START : OSC_INTRO, ANSI_MID);
		/* ESC not followed by bracket; restart. */
		pansi->ostate = OSC_START;
		if (ch == '[')
			return ANSI_MID;
		/*
		 * Other than an OS command, the only escape sequence we pass
		 * from the file is a CSI (ESC [). Don't pass other sequences,
		 * even if their chars are in LESSANSIMIDCHARS.
		 */
		if (content)
			return ANSI_ERR;
		break;
	case OSC_TYPENUM:
		if (ch >= '0' && ch <= '9')
		{
			if (ckd_mul(&pansi->otype, pansi->otype, 10) ||
			    ckd_add(&pansi->otype, pansi->otype, ch - '0'))
			{
				pansi->otype = UINT_MAX;
				return osc_return(pansi, OSC_STRING, ANSI_MID);
			}
			return osc_return(pansi, OSC_TYPENUM, ANSI_MID);
		}
		if (ch == ';')
			return osc_return(pansi, (pansi->otype == 8) ? OSC8_PARAMS : OSC_STRING, ANSI_MID);
		/* OSC is untyped */
		if (IS_CSI_START(ch))
			return osc_return(pansi, OSC_STRING_CSI, ANSI_MID);
		if (ch == '\7')
			return osc_return(pansi, OSC_END, valid_osc_type(pansi->otype, content) ? ANSI_END : ANSI_ERR);
		return osc_return(pansi, OSC_STRING, ANSI_MID);
	case OSC8_PARAMS:
		if (ch == ';')
			return osc_return(pansi, OSC8_URI, ANSI_MID);
		/* FALLTHRU */
	case OSC8_URI:
	case OSC_STRING:
		/* Look for ST. */
		if (ch == '\7')
			return osc_return(pansi, OSC_END, valid_osc_type(pansi->otype, content) ? ANSI_END : ANSI_ERR);
		if (IS_CSI_START(ch))
		{
			return osc_return(pansi,
					pansi->ostate == OSC8_URI ? OSC8_URI_CSI : OSC_STRING_CSI, ANSI_MID);
		}
		/* Stay in same ostate */
		return ANSI_MID;
	case OSC8_URI_CSI:
	case OSC_STRING_CSI:
		/* Got ESC of ST, expect backslash next. */
		if (ch == '\\')
			return osc_return(pansi, OSC_END, valid_osc_type(pansi->otype, content) ? ANSI_END : ANSI_ERR);
		/* ESC not followed by backslash. */
		return osc_return(pansi, OSC_END, ANSI_ERR);
	case OSC_END:
		return ANSI_END;
	case OSC8_NOT:
		/* cannot happen */
		break;
	}
	/* Check for SGR sequences */
	if (is_ansi_middle(ch))
		return ANSI_MID;
	if (is_ansi_end(ch))
		return ANSI_END;
	return ANSI_ERR;
}

public ansi_state ansi_step(struct ansi_state *pansi, LWCHAR ch)
{
	return ansi_step2(pansi, ch, TRUE);
}

/*
 * Return the current OSC8 parsing state.
 */
public osc8_state ansi_osc8_state(struct ansi_state *pansi)
{
	return pansi->ostate;
}

/*
 * Free an ansi_state structure.
 */
public void ansi_done(struct ansi_state *pansi)
{
	free(pansi);
}

/*
 * Are we in the middle of an ANSI escape sequence?
 */
public lbool line_in_ansi(void)
{
	return (line_ansi != NULL);
}

/*
 * Will w characters in attribute a fit on the screen?
 */
static lbool fits_on_screen(int w, int a)
{
	if (ctldisp == OPT_ON)
		/* We're not counting, so say that everything fits. */
		return TRUE;
	return (end_column - cshift + w + attr_ewidth(a) <= sc_width);
}

/*
 * If there is a mark at pos, mark the line in the status column or status line.
 */
public void pcheck_mark(POSITION pos)
{
	if ((status_col || status_line) && pos != NULL_POSITION)
	{
		char c = posmark(pos);
		if (c != '\0')
			line_mark_char = c;
	}
}

/*
 * Append a character and attribute to the line buffer.
 */
#define STORE_CHAR(ch,a,rep,pos) \
	do { \
		if (store_char((ch),(a),(rep),(pos))) return (1); \
	} while (0)

static int store_char(LWCHAR ch, int a, constant char *rep, POSITION pos)
{
	int w;
	size_t i;
	size_t replen;
	char repbuf[MAX_UTF_CHAR_LEN];
	int ov;
	lbool need_shift;

	ov = (a & (AT_UNDERLINE|AT_BOLD));
	if (ov != AT_NORMAL)
		last_overstrike = ov;

#if HILITE_SEARCH
	{
		int matches;
		int hl_attr = 0;
		int link_attr = 0;

		if (pos != NULL_POSITION && a != AT_ANSI)
		{
			hl_attr = is_hilited_attr(pos, pos+1, 0, &matches);
			if (in_osc8_link)
			{
				if (hl_attr != 0)
					link_attr = hl_attr | AT_UNDERLINE;
				else
					link_attr = use_color ? AT_COLOR_OSC8 : AT_UNDERLINE;
			}
		}
		if (hl_attr)
		{
			/*
			 * This character should be highlighted.
			 * Override the attribute passed in.
			 */
			a |= hl_attr;
			if (highest_hilite != NULL_POSITION && pos != NULL_POSITION && pos > highest_hilite)
				highest_hilite = pos;
			in_hilite = TRUE;
		} else 
		{
			a |= link_attr;
			if (in_hilite)
			{
				/*
				 * This is the first non-hilited char after a hilite.
				 * Resend the last ANSI sequence(s) to restore color.
				 */
				in_hilite = FALSE;
				resend_last_ansi(pos);
			}
		}
	}
#endif

	if (a == AT_ANSI) {
		w = 0;
	} else {
		char *p = &linebuf.buf[linebuf.end];
		LWCHAR prev_ch = (linebuf.end > 0) ? step_char(&p, -1, linebuf.buf) : 0;
		int prev_a = (linebuf.end > 0) ? linebuf.attr[linebuf.end-1] : 0;
		w = pwidth(ch, a, prev_ch, prev_a);
	}

	if (!fits_on_screen(w, a))
		return (1);

	if (rep == NULL)
	{
		repbuf[0] = (char) ch;
		replen = 1;
	} else
	{
		replen = utf_mode ? (size_t) utf_len(rep[0]) : 1; /*{{type-issue}}*/
		/* Make a copy since rep may point into linebuf (when overstriking),
		 * which add_linebuf may change. */
		memcpy(repbuf, rep, replen);
	}
	rep = repbuf;

	if (cshift == hshift)
	{
		if (line_pos == NULL_POSITION)
			line_pos = pos;
		/*
		 * If linebuf.end < linebuf.print, we are overstriking a char
		 * that was shifted off the screen (backc moved end below print).
		 * Don't copy shifted ANSI sequences yet; they would be put
		 * below print (so never output) and would overwrite the
		 * overstruck char, which rep may point to.
		 */
		if (shifted_ansi.end > 0 && linebuf.end >= linebuf.print)
		{
			/* Copy shifted ANSI sequences to beginning of line. */
			for (i = 0;  i < shifted_ansi.end;  i++)
				add_linebuf((char) shifted_ansi.data[i], AT_ANSI, 0);
			xbuf_reset(&shifted_ansi);
		}
		if (linebuf.end == linebuf.print+1)
		{
			/* If first char is a placeholder, the one before it is double-width.
			 * VS15 changes the double-width char to single-width, so replace the
			 * placeholder with this VS15. */
			if (ch == VARSEL_15 && (linebuf.attr[linebuf.end-1] & AT_PLACEHOLDER))
			{
				linebuf.end--;
				inc_end_column(-1);
			}
		} else if (linebuf.end == linebuf.print)
		{
			/* VS16 changes the previous single-width char to double-width.
			 * Add a placeholder to represent the second half of the
			 * double-width char. */
			if (ch == VARSEL_16)
			{
				char *p = &linebuf.buf[linebuf.end];
				LWCHAR prev_ch = (linebuf.end > 0) ? step_char(&p, -1, linebuf.buf) : 0;
				if (prev_ch != 0 && pwidth(prev_ch, a, 0, 0) == 1)
					add_linebuf(' ', rscroll_attr|AT_PLACEHOLDER, 0);
			}
		}
	}

	/* Add the char to the buf, even if we will left-shift it next. */
	need_shift = (cshift < hshift);
	if (!need_shift && w <= 0 && linebuf.end <= linebuf.print+1 && is_composing_char(ch) &&
		(linebuf.end == linebuf.print || (linebuf.end == linebuf.print+1 && (linebuf.attr[linebuf.end-1] & AT_PLACEHOLDER))))
		need_shift = TRUE;
	inc_end_column(w);
	if (need_shift && a == AT_ANSI)
		/* Save ANSI attributes; save all bytes of a multibyte char. */
		xbuf_add_data(&shifted_ansi, rep, replen);
	for (i = 0;  i < replen;  i++)
		add_linebuf(*rep++, a, 0);

	if (need_shift)
	{
		/* We haven't left-shifted enough yet. */
		if (linebuf.end > linebuf.print)
		{
			/* Shift left enough to put last byte of this char at print-1. */
			size_t i;
			for (i = 0; i < linebuf.print; i++)
			{
				linebuf.buf[i] = linebuf.buf[i+replen];
				linebuf.attr[i] = linebuf.attr[i+replen];
			}
			linebuf.end -= replen;
			cshift += w;
			/*
			 * If the char we just left-shifted was double width,
			 * the 2 spaces we shifted may be too much.
			 * Represent the "half char" at start of line with a highlighted space.
			 */
			while (cshift > hshift)
			{
				add_linebuf(' ', rscroll_attr|AT_PLACEHOLDER, 0);
				cshift--;
			}
		}
	}
	pcheck_mark(pos);
	return (0);
}

#define STORE_STRING(s,a,pos) \
	do { if (store_string((s),(a),(pos))) return (1); } while (0)

static int store_string(constant char *s, int a, POSITION pos)
{
	if (!fits_on_screen((int) strlen(s), a))
		return 1;
	for ( ;  *s != 0;  s++)
		STORE_CHAR((LWCHAR)*s, a, NULL, pos);
	return 0;
}

/*
 * Return number of spaces from col to the next tab stop.
 * col is relative to the start of the text, not including any line prefix.
 */
static int tab_spaces(int col)
{
	int to_tab = col;

	if (ntabstops < 2 || to_tab >= tabstops[ntabstops-1])
		to_tab = tabdefault -
		     ((to_tab - tabstops[ntabstops-1]) % tabdefault);
	else
	{
		int i;
		for (i = ntabstops - 2;  i >= 0;  i--)
			if (to_tab >= tabstops[i])
				break;
		to_tab = tabstops[i+1] - to_tab;
	}
	return to_tab;
}

/*
 * Append a tab to the line buffer.
 * Store spaces to represent the tab.
 */
#define STORE_TAB(a,pos) \
	do { if (store_tab((a),(pos))) return (1); } while (0)

static int store_tab(int attr, POSITION pos)
{
	int to_tab = tab_spaces(end_column - (int) linebuf.pfx_end); /*{{type-issue}}*/
	do {
		STORE_CHAR(' ', attr, " ", pos);
	} while (--to_tab > 0);
	return 0;
}

#define STORE_PRCHAR(c, pos) \
	do { if (store_prchar((c), (pos))) return 1; } while (0)

static int store_prchar(LWCHAR c, POSITION pos)
{
	/*
	 * Convert to printable representation.
	 */
	STORE_STRING(prchar(c), AT_BINARY|AT_COLOR_CTRL, pos);
	return 0;
}

static int flush_mbc_buf(POSITION pos)
{
	int i;

	for (i = 0; i < mbc_buf_index; i++)
	{
		LWCHAR ch = (LWCHAR) (unsigned char) mbc_buf[i];
		if (line_ansi != NULL)
		{
			/* Don't store printable representation inside escape sequence. */
			store_ansi(ch, NULL, pos);
		} else if (store_prchar(ch, pos))
			return mbc_buf_index - i;
	}
	return 0;
}

/*
 * Append a character to the line buffer.
 * Expand tabs into spaces, handle underlining, boldfacing, etc.
 * Returns 0 if ok, 1 if couldn't fit in buffer.
 */
public int pappend_b(char c, POSITION pos, lbool before_pendc)
{
	LWCHAR ch = (unsigned char) c;
	int r;

	if (pendc && !before_pendc)
	{
		if (ch == '\r' && pendc == '\r')
			return (0);
		if (do_append(pendc, NULL, pendpos))
		{
			/*
			 * The pending char doesn't fit.
			 * Discard it and tell the caller to back up over both it and
			 * the current char.
			 */
			pendc = '\0';
			if (pos != NULL_POSITION && pendpos != NULL_POSITION && pos > pendpos)
				return (int) (pos - pendpos) + 1;
			return (1);
		}
		pendc = '\0';
	}

	if (ch == '\r' && (proc_return == OPT_ON || (bs_mode == BS_SPECIAL && proc_return == OPT_OFF)))
	{
		if (mbc_buf_len > 0)  /* utf_mode must be on. */
		{
			/* Flush incomplete (truncated) sequence. */
			r = flush_mbc_buf(mbc_pos);
			mbc_buf_index = r + 1;
			mbc_buf_len = 0;
			if (r)
				return (mbc_buf_index);
		}

		/*
		 * Don't put the CR into the buffer until we see 
		 * the next char.  If the next char is a newline,
		 * discard the CR.
		 */
		pendc = ch;
		pendpos = pos;
		return (0);
	}

	if (!utf_mode)
	{
		r = do_append(ch, NULL, pos);
	} else
	{
		/* Perform strict validation in all possible cases. */
		if (mbc_buf_len == 0)
		{
		retry:
			mbc_buf_index = 1;
			*mbc_buf = c;
			if (IS_ASCII_OCTET(c))
				r = do_append(ch, NULL, pos);
			else if (IS_UTF8_LEAD(c))
			{
				mbc_buf_len = utf_len(c);
				mbc_pos = pos;
				return (0);
			} else
				/* UTF8_INVALID or stray UTF8_TRAIL */
				r = flush_mbc_buf(pos);
		} else if (IS_UTF8_TRAIL(c))
		{
			mbc_buf[mbc_buf_index++] = c;
			if (mbc_buf_index < mbc_buf_len)
				return (0);
			if (is_utf8_well_formed(mbc_buf, mbc_buf_index))
				r = do_append(get_wchar(mbc_buf), mbc_buf, mbc_pos);
			else
				/* Complete, but not shortest form, sequence. */
				mbc_buf_index = r = flush_mbc_buf(mbc_pos);
			mbc_buf_len = 0;
		} else
		{
			/* Flush incomplete (truncated) sequence.  */
			r = flush_mbc_buf(mbc_pos);
			mbc_buf_index = r + 1;
			mbc_buf_len = 0;
			/* Handle new char.  */
			if (!r)
				goto retry;
		}
	}
	if (r)
	{
		/* How many chars should caller back up? */
		r = (!utf_mode) ? 1 : mbc_buf_index;
	}
	return (r);
}

public int pappend(char c, POSITION pos)
{
	if (ff_starts_line < 0)
		ff_starts_line = (c == CONTROL('L'));
	return pappend_b(c, pos, FALSE);
}

public lbool line_is_ff(void)
{
	return (ff_starts_line == 1);
}

static int store_control_char(LWCHAR ch, constant char *rep, POSITION pos)
{
	if (ctldisp == OPT_ON)
	{
		/* Output the character itself. */
		STORE_CHAR(ch, AT_NORMAL, rep, pos);
	} else 
	{
		/* Output a printable representation of the character. */
		STORE_PRCHAR(ch, pos);
	}
	return (0);
}

/*
 * Remove invalid ANSI sequence.
 */
static void remove_ansi(void)
{
	constant char *start = (cshift < hshift) ? xbuf_char_data(&shifted_ansi): linebuf.buf;
	size_t *end = (cshift < hshift) ? &shifted_ansi.end : &linebuf.end;
	constant char *p = start + *end;
	LWCHAR bch;
	/* The removed sequence may have changed in_osc8_link; undo that. */
	in_osc8_link = line_ansi->in_osc8_link_before;
	if (line_ansi->escs_in_seq == 0)
	{
		/* Nothing of the sequence was stored. */
		xbuf_reset(&last_ansi);
		return;
	}
	/* Back up to the first ESC of the sequence (the escs_in_seq'th ESC from the end). */
	do {
		bch = step_charc(&p, -1, start);
		if (IS_CSI_START(bch) && --line_ansi->escs_in_seq == 0)
			break;
	} while (p > start);
	*end = ptr_diff(p, start);
	/* Never back up into the area before linebuf.print. */
	if (end == &linebuf.end && linebuf.end < linebuf.print)
		linebuf.end = linebuf.print;
	xbuf_reset(&last_ansi);
}

static int store_ansi(LWCHAR ch, constant char *rep, POSITION pos)
{
	osc8_state prev_ostate = ansi_osc8_state(line_ansi);
	switch (ansi_step2(line_ansi, ch, pos != NULL_POSITION))
	{
	case ANSI_MID: {
		STORE_CHAR(ch, AT_ANSI, rep, pos);
		/* Count stored ESCs, so remove_ansi can find the start of the sequence. */
		if (IS_CSI_START(ch))
			line_ansi->escs_in_seq++;
		switch (ansi_osc8_state(line_ansi))
		{
		case OSC8_PARAMS: in_osc8_link = FALSE; break;
		case OSC8_URI: if (prev_ostate == OSC8_URI) in_osc8_link = TRUE; break;
		default: break;
		}
		xbuf_add_char(&last_ansi, (char) ch);
		break; }
	case ANSI_END:
		STORE_CHAR(ch, AT_ANSI, rep, pos);
		/* Save the ANSI sequence, in case we need to resend it.
		 * But don't save OSC 8 sequences; they never need to be resent. */
		if (ansi_osc8_state(line_ansi) == OSC_START)
		{
			xbuf_add_char(&last_ansi, (char) ch);
			xbuf_set(&last_ansis[curr_last_ansi], &last_ansi);
			curr_last_ansi = (curr_last_ansi + 1) % NUM_LAST_ANSIS;
		}
		xbuf_reset(&last_ansi);
		clear_line_ansi();
		/* After ending an OSC 8 sequence, resend the last SGR sequence to restore color. */
		if (prev_ostate != OSC_START)
			resend_last_ansi(pos);
		break;
	case ANSI_ERR:
		remove_ansi();
		clear_line_ansi();
		break;
	default:
		break;
	}
	return (0);
} 

/*
 * Resend the last ANSI sequence(s) to restore color after we have temporarily
 * overridden the color with a hilite or OSC 8 link.
 */
static void resend_last_ansi(POSITION pos)
{
	int ai;
	for (ai = 0;  ai < NUM_LAST_ANSIS;  ai++)
	{
		int ax = (curr_last_ansi + ai) % NUM_LAST_ANSIS;
		size_t i;
		for (i = 0;  i < last_ansis[ax].end;  i++)
			store_char(last_ansis[ax].data[i], AT_ANSI, NULL, pos);
	}
}

static int store_bs(LWCHAR ch, constant char *rep, POSITION pos)
{
	if (proc_backspace == OPT_ONPLUS || (bs_mode == BS_CONTROL && proc_backspace == OPT_OFF))
		return store_control_char(ch, rep, pos);
	if (linebuf.end > 0 &&
		((linebuf.end <= linebuf.print && linebuf.buf[linebuf.end-1] == '\0') ||
	     (linebuf.end > 0 && linebuf.attr[linebuf.end - 1] & (AT_ANSI|AT_BINARY))))
		STORE_PRCHAR('\b', pos);
	else if (proc_backspace == OPT_OFF && bs_mode == BS_NORMAL)
		STORE_CHAR(ch, AT_NORMAL, NULL, pos);
	else if (proc_backspace == OPT_ON || (bs_mode == BS_SPECIAL && proc_backspace == OPT_OFF))
	{
		overstrike = backc();
		if (overstrike < 0)
		{
			overstrike = 0;
			STORE_PRCHAR('\b', pos);
		}
	}
	return 0;
}

static int do_append(LWCHAR ch, constant char *rep, POSITION pos)
{
	int a = AT_NORMAL;
	int in_overstrike = overstrike;

	if ((ctldisp == OPT_ONPLUS || pos == NULL_POSITION) && line_ansi == NULL)
	{
		line_ansi = ansi_start(ch);
		if (line_ansi != NULL)
		{
			ansi_in_line = TRUE;
			line_ansi->in_osc8_link_before = in_osc8_link;
		}
	}

	overstrike = 0;
	if (line_ansi != NULL)
		return store_ansi(ch, rep, pos);

	if (ch == '\b')
		return store_bs(ch, rep, pos);

	if (in_overstrike > 0)
	{
		/*
		 * Overstrike the character at the current position
		 * in the line buffer.  This will cause either 
		 * underline (if a "_" is overstruck), 
		 * bold (if an identical character is overstruck),
		 * or just replacing the character in the buffer.
		 */
		LWCHAR prev_ch;
		overstrike = utf_mode ? -1 : 0;
		if (utf_mode)
		{
			/* To be correct, this must be a base character.  */
			prev_ch = get_wchar(&linebuf.buf[linebuf.end]);
		} else
		{
			prev_ch = (unsigned char) linebuf.buf[linebuf.end];
		}
		a = linebuf.attr[linebuf.end];
		if (ch == prev_ch)
		{
			/*
			 * Overstriking a char with itself means make it bold.
			 * But overstriking an underscore with itself is
			 * ambiguous.  It could mean make it bold, or
			 * it could mean make it underlined.
			 * Use the previous overstrike to resolve it.
			 */
			if (ch == '_')
			{
				if ((a & (AT_BOLD|AT_UNDERLINE)) != AT_NORMAL)
					a |= (AT_BOLD|AT_UNDERLINE);
				else if (last_overstrike != AT_NORMAL)
					a |= last_overstrike;
				else
					a |= AT_BOLD;
			} else
				a |= AT_BOLD;
		} else if (ch == '_')
		{
			a |= AT_UNDERLINE;
			ch = prev_ch;
			rep = &linebuf.buf[linebuf.end];
		} else if (prev_ch == '_')
		{
			a |= AT_UNDERLINE;
		}
		/* Else we replace prev_ch, but we keep its attributes.  */
	} else if (in_overstrike < 0)
	{
		if (   is_composing_char(ch)
		    || is_combining_char(get_wchar(&linebuf.buf[linebuf.end]), ch))
			/* Continuation of the same overstrike.  */
			a = last_overstrike;
		else
			overstrike = 0;
	}

	if (utf_mode && is_omit_char(ch))
	{
		if (bs_mode == BS_CONTROL)
			STORE_STRING(prutfchar(ch), AT_BINARY, pos);
		return (0); /* omit the character. */
	}
	if (ch == '\t')
	{
		/*
		 * Expand a tab into spaces.
		 */
		if (proc_tab == OPT_ONPLUS || (bs_mode == BS_CONTROL && proc_tab == OPT_OFF))
			return store_control_char(ch, rep, pos);
		STORE_TAB(a, pos);
		return (0);
	}
	if ((!utf_mode || is_ascii_char(ch)) && control_char(ch))
	{
		return store_control_char(ch, rep, pos);
	} else if (utf_mode && ctldisp != OPT_ON && is_ubin_char(ch))
	{
		STORE_STRING(prutfchar(ch), AT_BINARY, pos);
	} else
	{
		STORE_CHAR(ch, a, rep, pos);
	}
	return (0);
}

/*
 *
 */
public int pflushmbc(void)
{
	int r = 0;

	if (mbc_buf_len > 0)
	{
		/* Flush incomplete (truncated) sequence.  */
		r = flush_mbc_buf(mbc_pos);
		mbc_buf_len = 0;
	}
	return r;
}

/*
 * Switch to normal attribute at end of line.
 * If full_pad is true, first fill out the line with spaces (for --status-line).
 */
static void add_attr_normal(lbool full_pad)
{
	if (line_ansi != NULL)
	{
		switch (line_ansi->ostate)
		{
		case OSC_END:
			break;
		default:
			/* We're in an unterminated sequence; remove it. */
			remove_ansi();
			/* Don't let pshift copy the removed chars to the next line. */
			if (linebuf.prev_end > linebuf.end)
				linebuf.prev_end = linebuf.end;
			break;
		}
		clear_line_ansi();
	}
	/* Pad before adding the SGR reset below. */
	if (full_pad)
	{
		while (end_column < sc_width + cshift)
			add_linebuf(' ', line_mark_attr, 1);
	}
	if (ctldisp != OPT_ONPLUS || !is_ansi_end('m'))
		return;
	addstr_linebuf("\033[m", AT_ANSI, 0);
	if (in_osc8_link) /* Don't send hyperlink clear if we know we don't need to. */
		addstr_linebuf("\033]8;;\033\\", AT_ANSI, 0);
}

/*
 * Terminate the line in the line buffer.
 */
public void pdone(lbool endline, lbool chopped, lbool forw, lbool full_pad)
{
	(void) pflushmbc();
	if (line_mark_char != '\0')
	{
		line_mark_attr = AT_HILITE|AT_COLOR_MARK;
		if (status_col)
			set_status_col(line_mark_char, line_mark_attr);
	}
	linebuf.prev_end = (!endline && !chopped) ? linebuf.end : 0;

	if (pendc && (pendc != '\r' || !endline))
		/*
		 * If we had a pending character, put it in the buffer.
		 * But discard a pending CR if we are at end of line
		 * (that is, discard the CR in a CR/LF sequence).
		 */
		(void) do_append(pendc, NULL, pendpos);

	if (chopped && rscroll_char)
	{
		char rscroll_utf8[MAX_UTF_CHAR_LEN+1];
		char *up = rscroll_utf8;

		/*
		 * Display the right scrolling char.
		 * If we've already filled the rightmost screen char 
		 * (in the buffer), overwrite it.
		 */
		if (end_column >= sc_width + cshift)
		{
			/* We've already written in the rightmost char. */
			end_column = right_column;
			linebuf.end = (size_t) right_curr;
			/*
			 * We've discarded everything after right_curr,
			 * possibly including an OSC 8 sequence that ends a link,
			 * so restore the link state as of right_curr
			 * (so add_attr_normal will close the link if necessary).
			 * Also forget any unfinished escape sequence;
			 * it was discarded too.
			 */
			if (line_ansi != NULL)
				clear_line_ansi();
			in_osc8_link = right_in_osc8;
		}
		add_attr_normal(FALSE);
		while (end_column < sc_width-1 + cshift) 
		{
			/*
			 * Space to last (rightmost) char on screen.
			 * This may be necessary if the char we overwrote
			 * was double-width.
			 */
			add_linebuf(' ', 0, 1);
		}
		/* Print rscroll char. */
		put_wchar(&up, rscroll_char);
		*up = '\0';
		addstr_linebuf(rscroll_utf8, rscroll_attr, 0);
		inc_end_column(1); /* assume rscroll_char is single-width */
	} else
	{
		add_attr_normal(status_line && (line_mark_attr != 0 || full_pad));
	}

	/*
	 * If we're coloring a status line, fill out the line with spaces.
	 */
	if (status_line && (line_mark_attr != 0 || full_pad)) {
		while (end_column < sc_width + cshift)
			add_linebuf(' ', line_mark_attr, 1);
		set_attr_line(line_mark_attr);
	}

	/*
	 * Add a newline if necessary,
	 * and append a '\0' to the end of the line.
	 * We output a newline if we're not at the right edge of the screen,
	 * or if the terminal doesn't auto wrap,
	 * or if this is really the end of the line AND the terminal ignores
	 * a newline at the right edge.
	 * (In the last case we don't want to output a newline if the terminal 
	 * doesn't ignore it since that would produce an extra blank line.
	 * But we do want to output a newline if the terminal ignores it in case
	 * the next line is blank.  In that case the single newline output for
	 * that blank line would be ignored!)
	 */
	if (end_column < sc_width + cshift || !auto_wrap || narrow_screen || (endline && defer_wrap) || ctldisp == OPT_ON)
	{
		add_linebuf('\n', AT_NORMAL, 0);
	} 
	else if (defer_wrap && end_column >= sc_width + cshift && forw)
	{
		/*
		 * Terminals with "defer_wrap" don't wrap until they *really* need
		 * to, i.e. when the character *after* the last one to fit on a
		 * line is output. But they are too hard to deal with when they
		 * get in the state where a full screen width of characters
		 * have been output but the cursor is sitting on the right edge
		 * instead of at the start of the next line.
		 * So we nudge them into wrapping by outputting a space 
		 * character plus a backspace.  But do this only if moving 
		 * forward; if we're moving backward and drawing this line at
		 * the top of the screen, the space would overwrite the first
		 * char on the next line.  We don't need to do this "nudge" 
		 * at the top of the screen anyway.
		 */
		add_linebuf(' ', AT_NORMAL, 1);
		add_linebuf('\b', AT_NORMAL, -1);
	}
	/*
	 * If a terminal moves the cursor to the next line immediately after
	 * writing into the last char of a line, the following line may get
	 * colored with the last char's background color before the color
	 * reset sequence is sent. Clear the line to reset the background color.
	 */
	if (auto_wrap && !defer_wrap && !narrow_screen && end_column >= sc_width + cshift)
		clear_after_line = TRUE;
	set_linebuf(linebuf.end, '\0', AT_NORMAL);
}

/*
 * Return the column number (screen position) of a given file position in its line,
 * or vice versa.
 * linepos = position of first char in line
 * cp->pos = position of char being queried
 * cp->col = column number of char being queried
 * saved_pos = position of a known column, or NULL_POSITION if no known column
 * saved_col = column number of a known column, or -1 if no known column
 *
 * This attempts to mimic the logic in pappend() and the store_*() functions.
 * Duplicating this complicated logic is not a good design.
 */

/*
 * Read one complete char (possibly UTF-8).
 * This must handle errors the same way pappend() does: malformed UTF-8
 * sequences are displayed with prchar(). In that case set *raw_width to
 * the width of the prchar strings and return the last character.
 */
static LWCHAR ch_read_utf8(int utf8_err, int *raw_width)
{
	char utf8_buf[MAX_UTF_CHAR_LEN];
	int utf8_len;
	int need;
	int ich;
	int i;
	LWCHAR last_ch = '\0';

	*raw_width = 0;
	if (ABORT_SIGS())
		return utf8_err;
	ich = ch_forw_get();
	if (ich < 0) /* includes EOI */
		return utf8_err;
	utf8_buf[0] = (char) ich;
	utf8_len = 1;
	if (!utf_mode || IS_ASCII_OCTET(ich))
		return (LWCHAR) (unsigned char) ich;
	if (IS_UTF8_LEAD(ich))
	{
		/*
		 * pappend_b always reads at least one byte after a lead byte,
		 * even if utf_len returns 1 (for 5- and 6-byte lead bytes).
		 */
		need = utf_len((char) ich);
		if (need < 2)
			need = 2;
		for (;;)
		{
			if (ABORT_SIGS())
				return utf8_err;
			ich = ch_forw_get();
			if (ich < 0) /* EOI: truncated sequence */
				break;
			if (!IS_UTF8_TRAIL(ich))
			{
				/* Truncated sequence; unread the byte that ended it. */
				(void) ch_back_get();
				break;
			}
			utf8_buf[utf8_len++] = (char) ich;
			if (utf8_len >= need)
			{
				if (is_utf8_well_formed(utf8_buf, utf8_len))
					return get_wchar(utf8_buf);
				break; /* complete, but not shortest form */
			}
		}
	}
	/* Invalid lead byte, stray trail byte, or invalid sequence. */
	for (i = 0; i < utf8_len; i++)
	{
		constant char *bin = prchar((LWCHAR) (unsigned char) utf8_buf[i]);
		int binlen = (int) strlen(bin);
		*raw_width += binlen;
		if (i == utf8_len-1 && binlen > 0)
			last_ch = (LWCHAR) (unsigned char) bin[binlen-1];
	}
	return last_ch;
}

struct col_pos { int col; POSITION pos; };

/*
 * Return the number of screen columns used to display a char
 * (not part of an ANSI sequence), if it is displayed at column col
 * and follows prev_ch. The result may be negative (for backspace).
 */
static int char_columns(LWCHAR ch, LWCHAR prev_ch, int col)
{
	int attr = 0; /* {{ ignoring attribute is not correct for magic cookie terminals }} */

	if (ch == '\b')
	{
		if (proc_backspace == OPT_ONPLUS || (bs_mode == BS_CONTROL && proc_backspace == OPT_OFF))
			return (int) strlen(prchar(ch));
		return (utf_mode && is_wide_char(prev_ch)) ? -2 : -1;
	}
	if (ch == '\t')
	{
		if (proc_tab == OPT_ONPLUS || (bs_mode == BS_CONTROL && proc_tab == OPT_OFF))
			return (int) strlen(prchar(ch));
		return tab_spaces(col);
	}
	if ((!utf_mode || is_ascii_char(ch)) && control_char(ch))
		return (int) strlen(prchar(ch));
	if (utf_mode && is_omit_char(ch))
		return (bs_mode == BS_CONTROL) ? (int) strlen(prutfchar(ch)) : 0;
	if (utf_mode && ctldisp != OPT_ON && is_ubin_char(ch))
		return (int) strlen(prutfchar(ch));
	return pwidth(ch, attr, prev_ch, attr);
}

static void col_vs_pos(POSITION linepos, mutable struct col_pos *cp, POSITION saved_pos, int saved_col)
{
	int col = (saved_col < 0) ? 0 : saved_col;
	LWCHAR prev_ch = 0;
	struct ansi_state *pansi = NULL;
	POSITION chpos;

	if (ch_seek(saved_pos != NULL_POSITION ? saved_pos : linepos))
		return;
	for (;;)
	{
		LWCHAR ch;
		int cw = 0;
		int raw_width;

		if (ABORT_SIGS())
			break;
		chpos = ch_tell();
		ch = ch_read_utf8('\n', &raw_width);
		if (raw_width > 0)
		{
			/*
			 * Invalid UTF-8: pappend_b stores it in binary form,
			 * bypassing ANSI processing. ch is the last char stored.
			 */
			cw = raw_width;
		} else if (ch == '\n') /* includes EOI and other errs */
			break;
		else if (pansi != NULL)
		{
			if (ansi_step(pansi, ch) != ANSI_MID)
			{
				ansi_done(pansi);
				pansi = NULL;
			}
		} else if (ctldisp == OPT_ONPLUS && (pansi = ansi_start(ch)) != NULL)
		{
			/* start of ansi sequence */
			(void) ansi_step(pansi, ch);
		} else
		{
			cw = char_columns(ch, prev_ch, col);
		}
		if (cp->pos != NULL_POSITION && chpos <= cp->pos && cp->pos < ch_tell()) /* found the position we want */
			break;
		col += cw;
		prev_ch = ch;
		if (cp->col >= 0 && col > cp->col && cw > 0) /* found the column we want */
			break;
	}
	if (pansi != NULL)
		ansi_done(pansi);
	cp->col = col;
	cp->pos = chpos;
}

public int col_from_pos(POSITION linepos, POSITION spos, POSITION saved_pos, int saved_col)
{
	struct col_pos cp;
	cp.pos = spos;
	cp.col = -1;
	col_vs_pos(linepos, &cp, saved_pos, saved_col);
	return cp.col;
}

public POSITION pos_from_col(POSITION linepos, int col, POSITION saved_pos, int saved_col)
{
	struct col_pos cp;
	cp.col = col + hshift - line_pfx_width();
	cp.pos = NULL_POSITION;
	col_vs_pos(linepos, &cp, saved_pos, saved_col);
	return cp.pos;
}

/*
 * Set an attribute on each char of the line in the line buffer.
 */
public void set_attr_line(int a)
{
	size_t i;

	for (i = linebuf.print;  i < linebuf.end;  i++)
		if ((linebuf.attr[i] & AT_COLOR) == 0 || (a & AT_COLOR) == 0)
			linebuf.attr[i] |= a;
}

/*
 * Set the char to be displayed in the status column.
 */
public void set_status_col(char c, int attr)
{
	set_pfx(0, c, attr);
}

/*
 * Get a character from the current line.
 * Return the character as the function return value,
 * and the character attribute in *ap.
 */
public int gline(size_t i, int *ap)
{
	if (is_null_line)
	{
		/*
		 * If there is no current line, we pretend the line is
		 * either "~" or "", depending on the "twiddle" flag.
		 */
		if (twiddle)
		{
			if (i == 0)
			{
				*ap = use_color ? AT_COLOR_TILDE : AT_BOLD;
				return '~';
			}
			--i;
		}
		/* Make sure we're back to AT_NORMAL before the '\n'.  */
		*ap = AT_NORMAL;
		return i ? '\0' : '\n';
	}

	if (i < linebuf.pfx_end)
	{
		*ap = linebuf.pfx_attr[i];
		return linebuf.pfx[i];
	}
	i += linebuf.print - linebuf.pfx_end;
	*ap = linebuf.attr[i];
	return (unsigned char) linebuf.buf[i];
}

/*
 * Should we clear to end of line after printing this line?
 */
public lbool should_clear_after_line(void)
{
	return clear_after_line;
}

/*
 * Indicate that there is no current line.
 */
public void null_line(void)
{
	is_null_line = TRUE;
	cshift = 0;
}

/*
 * Analogous to forw_line(), but deals with "raw lines":
 * lines which are not split for screen width.
 * {{ This is supposed to be more efficient than forw_line(). }}
 */
public POSITION forw_raw_line_len(POSITION curr_pos, size_t read_len, constant char **linep, size_t *line_lenp)
{
	size_t n;
	POSITION new_pos;
	lbool store;
	lbool first = TRUE;

	if (curr_pos == NULL_POSITION || ch_seek(curr_pos))
		return (NULL_POSITION);

	set_line_contig_pos(NULL_POSITION);
	store = (linep != NULL || line_lenp != NULL ||
	         (read_len != size_t_null && read_len > 0));
	n = 0;
	for (;;)
	{
		size_t avail;
		size_t take;
		constant unsigned char *span = ch_forw_span(&avail);
		constant unsigned char *nl;

		if (span == NULL)
		{
			if (first)
				return (NULL_POSITION);
			new_pos = ch_tell();
			break;
		}
		first = FALSE;
		if (ABORT_SIGS())
		{
			/*
			 * Match the byte loop: the current character has been read,
			 * and the line ends before it.
			 */
			ch_forw_skip(1);
			new_pos = ch_tell();
			break;
		}
		nl = (constant unsigned char *) memchr(span, '\n', avail);
		take = (nl == NULL) ? avail : (size_t) (nl - span);
		if (read_len != size_t_null && read_len > 0 && n + take >= read_len)
		{
			size_t need = read_len - n;
			if (need < take)
				take = need;
			if (store)
			{
				while (n + take > size_linebuf - 1)
				{
					if (expand_linebuf())
					{
						/*
						 * Overflowed the input buffer.
						 * Pretend the line ended here.
						 */
						take = size_linebuf - 1 - n;
						break;
					}
				}
				memcpy(linebuf.buf + n, span, take);
			}
			n += take;
			ch_forw_skip(take);
			new_pos = ch_tell();
			break;
		}
		if (store)
		{
			while (n + take > size_linebuf - 1)
			{
				if (expand_linebuf())
				{
					/*
					 * Overflowed the input buffer.
					 * Pretend the line ended here.
					 */
					take = size_linebuf - 1 - n;
					memcpy(linebuf.buf + n, span, take);
					n += take;
					ch_forw_skip(take);
					new_pos = ch_tell();
					goto done;
				}
			}
			memcpy(linebuf.buf + n, span, take);
		}
		n += take;
		if (nl != NULL)
		{
			ch_forw_skip(take + 1);
			new_pos = ch_tell();
			break;
		}
		ch_forw_skip(take);
	}
done:
	if (store)
		linebuf.buf[n] = '\0';
	if (linep != NULL)
		*linep = linebuf.buf;
	if (line_lenp != NULL)
		*line_lenp = n;
	return (new_pos);
}

public POSITION forw_raw_line(POSITION curr_pos, constant char **linep, size_t *line_lenp)
{
	return forw_raw_line_len(curr_pos, size_t_null, linep, line_lenp);
}

/*
 * Analogous to back_line(), but deals with "raw lines".
 * {{ This is supposed to be more efficient than back_line(). }}
 */
public POSITION back_raw_line(POSITION curr_pos, constant char **linep, size_t *line_lenp)
{
	size_t n;
	POSITION new_pos;
	lbool store;
	lbool overflow;

	if (curr_pos == NULL_POSITION || curr_pos <= ch_zero() ||
		ch_seek(curr_pos-1))
		return (NULL_POSITION);

	set_line_contig_pos(NULL_POSITION);
	store = (linep != NULL || line_lenp != NULL);
	n = size_linebuf;
	if (store)
		linebuf.buf[--n] = '\0';
	for (;;)
	{
		size_t avail;
		constant unsigned char *span = ch_back_span(&avail);
		size_t i;
		size_t take;

		if (span == NULL || avail == 0)
		{
			new_pos = ch_zero();
			break;
		}
		if (ABORT_SIGS())
		{
			/*
			 * Match the byte loop: step back over one character,
			 * then end the line after it.
			 */
			ch_back_skip(1);
			new_pos = ch_tell() + 1;
			break;
		}
		/* Find the last newline in the span. */
		take = avail;
		for (i = avail;  i > 0;  i--)
		{
			if (span[i-1] == '\n')
			{
				take = avail - i;
				break;
			}
		}
		overflow = FALSE;
		if (store)
		{
			while (take > n)
			{
				size_t old_size_linebuf = size_linebuf;
				char *fm;
				char *to;
				if (expand_linebuf())
				{
					/*
					 * Overflowed the input buffer.
					 * Pretend the line ended here.
					 */
					overflow = TRUE;
					take = n;
					break;
				}
				for (fm = linebuf.buf + old_size_linebuf - 1,
				      to = linebuf.buf + size_linebuf - 1;
				     fm >= linebuf.buf;  fm--, to--)
					*to = *fm;
				n += size_linebuf - old_size_linebuf;
			}
			memcpy(linebuf.buf + n - take, span + avail - take, take);
		}
		if (store)
			n -= take;
		if (overflow)
		{
			ch_back_skip(take);
			new_pos = ch_tell() + 1;
			break;
		}
		if (i > 0 && span[i-1] == '\n')
		{
			ch_back_skip(take + 1);
			new_pos = ch_tell() + 1;
			break;
		}
		ch_back_skip(avail);
	}
	if (linep != NULL)
		*linep = &linebuf.buf[n];
	if (line_lenp != NULL)
		*line_lenp = size_linebuf - 1 - n;
	return (new_pos);
}

/*
 * Skip cols printable columns at the start of line.
 * Return number of bytes skipped.
 */
public int skip_columns(int cols, constant char **linep, size_t *line_lenp)
{
	constant char *line = *linep;
	constant char *eline = line + *line_lenp;
	LWCHAR pch = 0;
	int col = 0;
	size_t bytes;

	while (col < cols && line < eline)
	{
		LWCHAR ch = step_charc(&line, +1, eline);
		struct ansi_state *pansi = (ctldisp == OPT_ONPLUS) ? ansi_start(ch) : NULL;
		if (pansi != NULL)
		{
			skip_ansi(pansi, ch, &line, eline);
			ansi_done(pansi);
			pch = 0;
		} else
		{
			/* Use the same widths as col_vs_pos, so we skip what is displayed. */
			col += char_columns(ch, pch, col);
			pch = ch;
		}
	}
	bytes = ptr_diff(line, *linep);
	*linep = line;
	*line_lenp -= bytes;
	return (int) bytes; /*{{type-issue}}*/
}

/*
 * Append a string to the line buffer.
 */
static int pappstr(constant char *str)
{
	while (*str != '\0')
	{
		if (pappend(*str++, NULL_POSITION))
			/* Doesn't fit on screen. */
			return 1;
	}
	return 0;
}

/*
 * Load a string into the line buffer.
 * If the string is too long to fit on the screen (minus reserve chars),
 * truncate the beginning of the string to fit.
 */
public void load_line(constant char *str, int attr, int reserve)
{
	int save_hshift = hshift;
	hshift = 0;

	/* We're overwriting the line buffer, so what's in it will no longer be contiguous. */
	set_line_contig_pos(NULL_POSITION);

	sc_width -= reserve;
	for (;;)
	{
		prewind(FALSE);
		if (pappstr(str) == 0)
			break;
		/*
		 * Didn't fit on screen; increase left shift by one.
		 * {{ This gets very inefficient if the string
		 * is much longer than the screen width. }}
		 */
		hshift += 1;
	}
	set_linebuf(linebuf.end, '\0', AT_NORMAL);
	linebuf.prev_end = 0;
	sc_width += reserve;

	/* Color the prompt unless it has ansi sequences in it. */
	if (!ansi_in_line)
	{
		size_t i;
		for (i = linebuf.print;  i < linebuf.end;  i++)
			set_linebuf(i, linebuf.buf[i], attr);
	}
	hshift = save_hshift;
}

/*
 * Find the length of the longest displayed line on the screen.
 */
public int longest_line_width(void)
{
	POSITION pos;
	int save_width = sc_width;
	int save_cshift = cshift;
	int save_hshift = hshift;
	int save_status_line = status_line;
	int sindex;
	int longest = 0;

	sc_width = INT_MAX; /* so forw_line() won't chop */
	hshift = cshift = 0; /* so sc_width+cshift doesn't overflow */
	status_line = 0; /* so pdone doesn't pad line to sc_width (INT_MAX) */
	for (sindex = TOP; sindex < sc_height-1; sindex++)
		if ((pos = position(sindex)) != NULL_POSITION)
			break;
	for (; sindex < sc_height-1 && pos != NULL_POSITION; sindex++)
	{
		pos = forw_line(pos, NULL, NULL);
		if (end_column > longest)
			longest = end_column;
	}
	sc_width = save_width;
	hshift = save_hshift;
	cshift = save_cshift;
	status_line = save_status_line;
	return longest;
}

/*
 * Find the shift necessary to show the end of the longest displayed line.
 */
public int rrshift(void)
{
	int longest = longest_line_width();
	if (longest < sc_width)
		return 0;
	return longest - sc_width;
}

/*
 * Get the color_map index associated with a given attribute.
 */
static int lookup_color_index(int attr)
{
	int cx;
	for (cx = 0;  cx < countof(color_map);  cx++)
		if (color_map[cx].attr == attr)
			return cx;
	return -1;
}

static int color_index(int attr)
{
	if (use_color && (attr & AT_COLOR))
		return lookup_color_index(attr & AT_COLOR);
	if (attr & AT_UNDERLINE)
		return lookup_color_index(AT_UNDERLINE);
	if (attr & AT_BOLD)
		return lookup_color_index(AT_BOLD);
	if (attr & AT_BLINK)
		return lookup_color_index(AT_BLINK);
	if (attr & AT_STANDOUT)
		return lookup_color_index(AT_STANDOUT);
	return -1;
}

/*
 * Set the color string to use for a given attribute.
 */
public int set_color_map(int attr, constant char *colorstr)
{
	int cx = color_index(attr);
	if (cx < 0)
		return -1;
	if (strlen(colorstr)+1 > sizeof(color_map[cx].color))
		return -1;
	if (*colorstr != '\0' && parse_color(colorstr, NULL, NULL, NULL) == CT_NULL)
		return -1;
	strcpy(color_map[cx].color, colorstr);
	return 0;
}

/*
 * Get the color string to use for a given attribute.
 */
public constant char * get_color_map(int attr)
{
	int cx = color_index(attr);
	if (cx < 0)
		return NULL;
	return color_map[cx].color;
}
