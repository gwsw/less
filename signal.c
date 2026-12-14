#include <errno.h>
/*
 * Copyright (C) 1984-2026  Mark Nudelman
 *
 * You may distribute under the terms of either the GNU General Public
 * License or the Less License, as specified in the README file.
 *
 * For more information, see the README file.
 */


/*
 * Routines dealing with signals.
 *
 * A signal usually merely causes a bit to be set in the "signals" word.
 * At some convenient time, the mainline code checks to see if any
 * signals need processing by calling psignal().
 * If we happen to be reading from a file [in iread()] at the time
 * the signal is received, we call intio to interrupt the iread.
 */

#include "less.h"
#include <signal.h>

/*
 * "sigs" contains bits indicating signals which need to be processed.
 */
public int sigs;

extern int sc_width, sc_height;
extern int linenums;
extern int wscroll;
extern int quit_on_intr;
extern lbool quitting;
extern long jump_sline_fraction;

/*
 * Interrupt signal handler.
 */
#if MSDOS_COMPILER!=WIN32C
	/* ARGSUSED*/
static RETSIGTYPE u_interrupt(int type)
{
	(void) type;
#if OS2
	LSIGNAL(SIGINT, SIG_ACK);
#endif
	LSIGNAL(SIGINT, u_interrupt);
	sigs |= S_INTERRUPT;
#if MSDOS_COMPILER==DJGPPC
	/*
	 * If a keyboard has been hit, it must be Ctrl-C
	 * (as opposed to Ctrl-Break), so consume it.
	 * (Otherwise, Less will beep when it sees Ctrl-C from keyboard.)
	 */
	if (kbhit())
		getkey();
#endif
	polling_ok();
	intio();
}
#endif

#ifdef SIGTSTP
/*
 * "Stop" (^Z) signal handler.
 */
	/* ARGSUSED*/
static RETSIGTYPE stop(int type)
{
	(void) type;
	LSIGNAL(SIGTSTP, stop);
	sigs |= S_STOP;
	intio();
}
#endif

#ifdef SIGALRM
static RETSIGTYPE sigalarm(int type)
{
	(void) type;
	LSIGNAL(SIGALRM, sigalarm);
	sigs |= S_TIMER;
	intio();
}
#endif

#undef SIG_LESSWINDOW
#ifdef SIGWINCH
#define SIG_LESSWINDOW SIGWINCH
#else
#ifdef SIGWIND
#define SIG_LESSWINDOW SIGWIND
#endif
#endif

#ifdef SIG_LESSWINDOW
/*
 * "Window" change handler
 */
	/* ARGSUSED*/
public RETSIGTYPE lwinch(int type)
{
	(void) type;
	LSIGNAL(SIG_LESSWINDOW, lwinch);
#if LESSTEST
	/*
	 * Ignore window changes during lesstest.
	 * Changes in the real window are unrelated to the simulated
	 * screen used by lesstest.
	 */
	if (is_lesstest())
		return;
#endif
	sigs |= S_WINCH;
	intio();
}
#endif

#if MSDOS_COMPILER==WIN32C
/*
 * Handle CTRL-C and CTRL-BREAK keys.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

static BOOL WINAPI wbreak_handler(DWORD dwCtrlType)
{
	switch (dwCtrlType)
	{
	case CTRL_C_EVENT:
	case CTRL_BREAK_EVENT:
		sigs |= S_INTERRUPT;
		return (TRUE);
	default:
		break;
	}
	return (FALSE);
}
#endif

static RETSIGTYPE terminate(int type)
{
	(void) type;
	/* If we're already quitting, let that finish. */
	if (quitting)
		return;
	quit(15);
}

/*
 * Handle a SIGUSR signal.
 */
#ifdef SIGUSR1
static void sigusr(constant char *var)
{
	constant char *cmd = lgetenv(var);
	if (isnullenv(cmd))
		return;
	ungetsc(cmd);
}

static RETSIGTYPE sigusr1(int type)
{
	(void) type;
	LSIGNAL(SIGUSR1, sigusr1);
	sigs |= S_USR1;
	intio();
}
#endif

/*
 * Restore signals to defaults.
 * If keep_intr is set, leave the SIGINT and SIGQUIT handlers unchanged.
 */
static void default_signals(lbool keep_intr)
{
	if (!keep_intr)
	{
#if MSDOS_COMPILER==WIN32C
		SetConsoleCtrlHandler(wbreak_handler, FALSE);
#else
		(void) LSIGNAL(SIGINT, SIG_DFL);
#endif
#ifdef SIGQUIT
		(void) LSIGNAL(SIGQUIT, SIG_DFL);
#endif
	}
#ifdef SIGTSTP
	(void) LSIGNAL(SIGTSTP, SIG_DFL);
#endif
#ifdef SIGWINCH
	(void) LSIGNAL(SIGWINCH, SIG_IGN);
#endif
#ifdef SIGWIND
	(void) LSIGNAL(SIGWIND, SIG_IGN);
#endif
#ifdef SIGTERM
	(void) LSIGNAL(SIGTERM, SIG_DFL);
#endif
#ifdef SIGHUP
	(void) LSIGNAL(SIGHUP, SIG_DFL);
#endif
#ifdef SIGALRM
	(void) LSIGNAL(SIGALRM, SIG_DFL);
#endif
#ifdef SIGUSR1
	(void) LSIGNAL(SIGUSR1, SIG_DFL);
#endif
}

/*
 * Set up the signal handlers.
 */
public void init_signals(lbool on)
{
	if (on)
	{
		/*
		 * Set signal handlers.
		 */
#if MSDOS_COMPILER==WIN32C
		SetConsoleCtrlHandler(wbreak_handler, TRUE);
#else
		(void) LSIGNAL(SIGINT, u_interrupt);
#endif
#ifdef SIGTSTP
		(void) LSIGNAL(SIGTSTP, !secure_allow(SF_STOP) ? SIG_IGN : stop);
#endif
#ifdef SIGWINCH
		(void) LSIGNAL(SIGWINCH, lwinch);
#endif
#ifdef SIGWIND
		(void) LSIGNAL(SIGWIND, lwinch);
#endif
#ifdef SIGQUIT
		(void) LSIGNAL(SIGQUIT, SIG_IGN);
#endif
#ifdef SIGTERM
		(void) LSIGNAL(SIGTERM, terminate);
#endif
#ifdef SIGHUP
		(void) LSIGNAL(SIGHUP, terminate);
#endif
#ifdef SIGALRM
		(void) LSIGNAL(SIGALRM, sigalarm);
#endif
#ifdef SIGUSR1
		(void) LSIGNAL(SIGUSR1, sigusr1);
#endif
	} else
	{
		default_signals(FALSE);
	}
}

#if !MSDOS_COMPILER
/*
 * Set signal handlers for use while piping data to a shell command.
 * Like init_signals(FALSE), but the command receives keyboard signals too;
 * less should not die from them, but an interrupt should stop sending
 * data to the command.
 */
public void init_pipe_signals(void)
{
	(void) LSIGNAL(SIGINT, u_interrupt);
#ifdef SIGQUIT
	(void) LSIGNAL(SIGQUIT, SIG_IGN);
#endif
	default_signals(TRUE);
}
#endif

/*
 * Process any signals we have received.
 * A received signal cause a bit to be set in "sigs".
 */
public void psignals(void)
{
	int tsignals;

	if ((tsignals = sigs) == 0)
		return;
	sigs = 0;

#ifdef SIGTSTP
	if (tsignals & S_STOP)
	{
		/*
		 * Clean up the terminal.
		 */
#ifdef SIGTTOU
		LSIGNAL(SIGTTOU, SIG_IGN);
#endif
		clear_bot();
		term_deinit();
		flush();
		raw_mode(FALSE);
#ifdef SIGTTOU
		LSIGNAL(SIGTTOU, SIG_DFL);
#endif
		LSIGNAL(SIGTSTP, SIG_DFL);
		kill(getpid(), SIGTSTP);
		/*
		 * ... Bye bye. ...
		 * Hopefully we'll be back later and resume here...
		 * Reset the terminal and arrange to repaint the
		 * screen when we get back to the main command loop.
		 */
		LSIGNAL(SIGTSTP, stop);
		raw_mode(TRUE);
		term_init();
		screen_trashed();
		tsignals |= S_WINCH;
	}
#endif
#ifdef S_WINCH
	if (tsignals & S_WINCH)
	{
		int old_width, old_height;
		/*
		 * Re-execute scrsize() to read the new window size.
		 */
		old_width = sc_width;
		old_height = sc_height;
		update_term();
		if (sc_width != old_width || sc_height != old_height)
			screen_size_changed();
		screen_trashed();
	}
#endif
	if (tsignals & S_INTERRUPT)
	{
#if MSDOS_COMPILER!=WIN32C
		lbell();
#endif
		if (quit_on_intr)
			quit(QUIT_INTERRUPT);
#if HILITE_SEARCH
		set_filter_pattern(NULL, 0); /* Clear filters */
#endif
		getcc_clear();
#if MSDOS_COMPILER==WIN32C
		win32_getch_clear();
#endif
	}
#ifdef SIGUSR1
	/* Do this after S_INTERRUPT so getcc_clear doesn't discard the commands. */
	if (tsignals & S_USR1)
		sigusr("LESS_SIGUSR1");
#endif
}
