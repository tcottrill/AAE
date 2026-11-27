#include "cab_shift.h"

CabShiftOut cab_shift_step(CabShiftState* s, const CabShiftIn& in)
{
	CabShiftOut o = {};

	if (!in.active)
	{
		// Layer off (or just switched off, or the device went away): forget
		// everything so nothing is left held, and behave as if we were not here.
		*s = CabShiftState{};
		o.start1_to_game = in.start1;
		return o;
	}

	if (in.start1)
	{
		if (!s->held)
		{
			// First frame of the hold. Whatever is already down is the
			// baseline, not a press: a stick held right before Start 1 went
			// down must not open the menu.
			s->held = true;
			s->used = false;
			s->tap = 0;
		}
		else
		{
			const bool right  = in.right  && !s->prevRight;
			const bool down   = in.down   && !s->prevDown;
			const bool start2 = in.start2 && !s->prevStart2;

			// Right wins over down, so a diagonal push opens the menu and
			// does not also pause.
			if (right)      o.menu = true;
			else if (down)  o.pause = true;
			if (start2)     o.cancel = true;

			if (right || down || start2) s->used = true;
		}

		s->prevRight  = in.right;
		s->prevDown   = in.down;
		s->prevStart2 = in.start2;
		o.swallow = true;
		return o;
	}

	if (s->held)
	{
		s->held = false;
		// A hold that did nothing was a plain Start press: deliver it now.
		if (!s->used) s->tap = CAB_SHIFT_TAP_FRAMES;
	}

	if (s->tap > 0)
	{
		o.start1_to_game = true;
		s->tap--;
	}
	return o;
}
