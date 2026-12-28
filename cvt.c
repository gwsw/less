/*
 * Copyright (C) 1984-2026  Mark Nudelman
 *
 * You may distribute under the terms of either the GNU General Public
 * License or the Less License, as specified in the README file.
 *
 * For more information, see the README file.
 */

/*
 * Routines to convert text in various ways.  Used by search.
 */

#include "less.h"
#include "charset.h"

extern int utf_mode;
extern int ctldisp;

/*
 * Get the length of a buffer needed to convert a string.
 */
public size_t cvt_length(size_t len, int ops)
{
	(void) ops;
	if (utf_mode)
		/*
		 * Just copying a string in UTF-8 mode can cause it to grow 
		 * in length.
		 * Four output bytes for one input byte is the worst case.
		 */
		len *= 4;
	return (len + 1);
}

/*
 * Allocate a chpos array for use by cvt_text.
 */
public int * cvt_alloc_chpos(size_t len)
{
	size_t i;
	int *chpos = (int *) ecalloc(len, sizeof(int));
	/* Initialize all entries to an invalid position. */
	for (i = 0;  i < len;  i++)
		chpos[i] = -1;
	return (chpos);
}

/*
 * Is ch displayed with zero width?
 */
static lbool cvt_zero_width(LWCHAR prev_ch, LWCHAR ch)
{
	if (!utf_mode || is_ascii_char(ch))
		return (ch != '\t' && control_char(ch) && ctldisp == OPT_ON);
	return (is_composing_char(ch) || is_combining_char(prev_ch, ch));
}

/*
 * Delete the char before *pdst, and any zero-width chars that
 * follow it, like a backspace does when the line is displayed.
 * Return FALSE if that would delete a char before floor,
 * which follows an escape sequence or a binary char,
 * or if there is no base char (only zero-width chars precede *pdst).
 * Such a backspace is displayed rather than processed.
 */
static lbool cvt_backc(char *odst, char **pdst, constant char *floor)
{
	char *p = *pdst;
	LWCHAR ch;

	if (p <= floor)
		return FALSE;
	ch = step_char(&p, -1, odst);
	/* Skip back over zero-width chars to their base char. */
	while (p > odst)
	{
		char *q = p;
		LWCHAR prev_ch = step_char(&q, -1, odst);
		if (!cvt_zero_width(prev_ch, ch))
			break;
		if (p <= floor)
			return FALSE;
		ch = prev_ch;
		p = q;
	}
	if (p == odst && cvt_zero_width(0, ch))
		return FALSE;
	*pdst = p;
	return TRUE;
}

/*
 * Return TRUE if cvt_text would copy the string unchanged.
 */
static lbool cvt_unchanged(constant char *osrc, size_t len, int ops)
{
	size_t i = 0;

	lbool ascii_omit = ((ops & CVT_OMIT) && utf_mode && ascii_omit_char());

	if ((ops & CVT_CRLF) && len > 0 && osrc[len-1] == '\r')
		return (FALSE);

	while (i < len)
	{
		unsigned char c = (unsigned char) osrc[i];
		if (c < 0x80 || !utf_mode)
		{
			if (c < ' ' || c >= 0x7f ||
			    ((ops & CVT_TO_LC) && c >= 'A' && c <= 'Z') || ascii_omit)
			{
				if ((ops & CVT_BS) && c == '\b')
					return (FALSE);
				if ((ops & CVT_ANSI) && (c == ESC || (!utf_mode && c == CSI)))
					return (FALSE);
				if ((ops & CVT_TO_LC) && c >= 'A' && c <= 'Z')
					return (FALSE);
				if (ascii_omit && is_omit_char(c))
					return (FALSE);
			}
			i++;
			continue;
		}
		{
			constant char *p = osrc + i;
			constant char *csrc = p;
			LWCHAR ch = step_charc(&p, +1, osrc + len);
			if ((ch >= 0xD800 && ch <= 0xDFFF) || ch > 0x10FFFF)
			{
				p = csrc + 1;
				ch = (LWCHAR) c;
			}
			if (p == csrc + 1)
				return (FALSE); /* Invalid UTF-8 byte; put_wchar re-encodes it. */
			if ((ops & CVT_ANSI) && IS_CSI_START(ch))
				return (FALSE);
			if ((ops & CVT_OMIT) && is_omit_char(ch))
				return (FALSE);
			i = ptr_diff(p, osrc);
		}
	}
	return (TRUE);
}

/*
 * Convert a line that contains ANSI sequences but no backspaces,
 * copying the other characters and dropping the sequences.
 * Return FALSE if the line needs the general conversion.
 */
static lbool cvt_ansi_copy(mutable char *odst, constant char *osrc, mutable int *chpos, mutable size_t *lenp, int ops, constant char *src_end)
{
	constant char *src;
	char *dst = odst;
	lbool ascii_omit = ((ops & CVT_OMIT) && utf_mode && ascii_omit_char());

	if ((ops & CVT_BS) && memchr(osrc, '\b', ptr_diff(src_end, osrc)) != NULL)
		return (FALSE);
	for (src = osrc;  src < src_end;  )
	{
		constant char *csrc = src;
		size_t src_pos = ptr_diff(src, osrc);
		unsigned char c = (unsigned char) *src;
		LWCHAR ch;
		if (c >= ' ' && c < 0x7f && c != ESC &&
		    !((ops & CVT_TO_LC) && c >= 'A' && c <= 'Z') && !ascii_omit)
		{
			/* Common case: a printable ASCII character is copied unchanged. */
			if (chpos != NULL)
				chpos[ptr_diff(dst, odst)] = (int) src_pos;
			*dst++ = (char) c;
			src++;
			continue;
		}
		if (c < 0x80 || !utf_mode)
		{
			ch = c;
			src++;
		} else
		{
			ch = step_charc(&src, +1, src_end);
			if ((ch >= 0xD800 && ch <= 0xDFFF) || ch > 0x10FFFF)
			{
				src = csrc + 1;
				ch = c;
			}
		}
		if ((ops & CVT_ANSI) && IS_CSI_START(ch))
		{
			src = skip_ansi_seq(ch, src, src_end);
			continue;
		}
		if (utf_mode && c >= 0x80 && src == csrc + 1)
			return (FALSE); /* Invalid UTF-8 byte; put_wchar re-encodes it. */
		if ((ops & CVT_OMIT) && utf_mode && (ascii_omit || ch >= 0x80) && is_omit_char(ch))
			return (FALSE);
		{
			char *cdst = dst;
			size_t dst_pos = ptr_diff(dst, odst);
			if ((ops & CVT_TO_LC) && IS_UPPER(ch))
				ch = TO_LOWER(ch);
			if (src == csrc + 1 && ch == c)
				*dst++ = (char) ch;
			else
				put_wchar(&dst, ch);
			if (chpos != NULL)
			{
				while (cdst++ < dst)
					chpos[dst_pos++] = (int) src_pos;
			}
		}
	}
	if (chpos != NULL)
		chpos[ptr_diff(dst, odst)] = (int) ptr_diff(src, osrc);
	if ((ops & CVT_CRLF) && dst > odst && dst[-1] == '\r')
		dst--;
	*dst = '\0';
	if (lenp != NULL)
		*lenp = ptr_diff(dst, odst);
	return (TRUE);
}

/*
 * Convert text.  Perform the transformations specified by ops.
 * Returns converted text in odst.  The original offset of each
 * odst character (when it was in osrc) is returned in the chpos array.
 */
public void cvt_text(mutable char *odst, constant char *osrc, mutable int *chpos, mutable size_t *lenp, int ops)
{
	char *dst;
	constant char *src;
	constant char *src_end;
	LWCHAR ch;
	char *bs_floor = odst; /* a backspace can't delete chars before this */
	char *bs_deleted_end = NULL; /* end of the chars deleted by the last backspace */

	if (lenp != NULL)
		src_end = osrc + *lenp;
	else
		src_end = osrc + strlen(osrc);

	if (cvt_unchanged(osrc, ptr_diff(src_end, osrc), ops))
	{
		size_t len = ptr_diff(src_end, osrc);
		size_t i;
		memcpy(odst, osrc, len);
		odst[len] = '\0';
		if (chpos != NULL)
		{
			for (i = 0;  i <= len;  i++)
				chpos[i] = (int) i;
		}
		if (lenp != NULL)
			*lenp = len;
		return;
	}
	if ((ops & CVT_ANSI) && cvt_ansi_copy(odst, osrc, chpos, lenp, ops, src_end))
		return;

	for (src = osrc, dst = odst;  src < src_end;  )
	{
		size_t src_pos = ptr_diff(src, osrc);
		size_t dst_pos = ptr_diff(dst, odst);
		struct ansi_state *pansi;
		constant char *csrc = src;
		char *deleted_end = bs_deleted_end;
		bs_deleted_end = NULL;
		ch = step_charc(&src, +1, src_end);
		if (utf_mode && ((ch >= 0xD800 && ch <= 0xDFFF) || ch > 0x10FFFF))
		{
			/* Don't pass invalid or surrogate codepoints to regex library. */
			src = csrc + 1;
			ch = (LWCHAR) (unsigned char) *csrc;
		}
		if ((ops & CVT_BS) && ch == '\b' && cvt_backc(odst, &dst, bs_floor))
		{
			/* Deleted backspace and preceding char. */
			bs_deleted_end = odst + dst_pos;
		} else if (deleted_end != NULL && ch == '_' && *dst != '_')
		{
			/* Char overstruck with underscore: keep the X and drop the "_". */
			dst = deleted_end;
		} else if ((ops & CVT_ANSI) && (pansi = ansi_start(ch)) != NULL)
		{
			/* Skip to end of ANSI escape sequence. */
			while (src < src_end)
			{
				if (ansi_step(pansi, ch) != ANSI_MID)
					break;
				ch = step_charc(&src, +1, src_end);
			}
			ansi_done(pansi);
			bs_floor = dst;
		} else if ((ops & CVT_OMIT) && utf_mode && is_omit_char(ch))
		{
			; /* Omit char */
		} else
		{
			/* Just copy the char to the destination buffer. */
			char *cdst = dst;
			lbool binary;
			if (!utf_mode || is_ascii_char(ch))
				binary = (ch != '\t' && control_char(ch) && ctldisp != OPT_ON);
			else
				binary = (src == csrc + 1) || /* invalid UTF-8 */
				         (ctldisp != OPT_ON && is_ubin_char(ch)) ||
				         is_omit_char(ch); /* not omitted, displayed as binary */
			if ((ops & CVT_TO_LC) && IS_UPPER(ch))
				ch = TO_LOWER(ch);
			put_wchar(&dst, ch);
			if (binary)
				/* Displayed as a printable string, which a backspace can't overstrike. */
				bs_floor = dst;
			/* Record the original position of the char. */
			if (chpos != NULL)
			{
				while (cdst++ < dst)
					chpos[dst_pos++] = (int) src_pos; /*{{type-issue}}*/
			}
		}
	}
	/*
	 * Map the end of the converted text to the end of the source,
	 * so that chpos[len] is valid (e.g. for a match ending at end of line).
	 * If a trailing CR is removed below, chpos[len] is then the CR's
	 * own source offset, which was recorded when the CR was copied.
	 */
	if (chpos != NULL)
		chpos[ptr_diff(dst, odst)] = (int) ptr_diff(src, osrc); /*{{type-issue}}*/
	if ((ops & CVT_CRLF) && dst > odst && dst[-1] == '\r')
		dst--;
	*dst = '\0';
	if (lenp != NULL)
		*lenp = ptr_diff(dst, odst);
}
