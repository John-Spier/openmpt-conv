#pragma once
// Furnace pattern writing shared by the song builders.
#include "furnace_host.h"

#include <stdexcept>

namespace conv
{
// Pattern row writer with run-length rows: idle ticks extend the previous
// row's speed, so long notes do not consume pattern rows.
class PatternWriter
{
public:
	static constexpr int rowsPerPattern = 256, maxOrders = 256;
	// Effects take the first free column of a row, so channels only need as
	// many columns as they use (DefleMask allows four).
	enum Fx { FxPitch, FxPan, FxLegato, FxOff0, FxOff1, FxOff2, FxSpeed, FxJump, FxCount };

	PatternWriter(DivSubSong &sub, int channels) : sub(sub), channels(channels)
	{
		for(int c = 0; c < channels; ++c) sub.pat[c].effectCols = DIV_MAX_EFFECTS;
	}
	void BeginFrame(bool boundary)
	{
		frameEmpty = true;
		forceBoundary = boundary;
	}
	short *Cell(int chan)
	{
		if(frameEmpty)
		{
			frameEmpty = false;
			NewRow();
		}
		return Row(chan);
	}
	void EndFrame()
	{
		if(!frameEmpty) return;
		if(order < 0 || speed >= 255 || forceBoundary)
			NewRow();
		else
			++speed;
	}
	int Finish(int loopOrder)
	{
		if(order < 0) NewRow();
		FinishRow();
		SetFx(Row(0), FxJump, 0x0b, loopOrder);
		sub.patLen = rowsPerPattern;
		sub.ordersLen = order + 1;
		for(int c = 0; c < channels; ++c)
		{
			int used = 1;
			for(int o = 0; o <= order; ++o)
			{
				sub.orders.ord[c][o] = static_cast<unsigned char>(o);
				const DivPattern *p = sub.pat[c].getPattern(o, false);
				for(int r = 0; p && r < rowsPerPattern; ++r)
					for(int x = used; x < DIV_MAX_EFFECTS; ++x)
						if(p->newData[r][DIV_PAT_FX(x)] >= 0) used = x + 1;
			}
			sub.pat[c].effectCols = static_cast<unsigned char>(used);
		}
		return order + 1;
	}
	int Order() const { return order; }
	int RowIndex() const { return row; }
	// An effect replaces the same effect in the row unless replace is false.
	static void SetFx(short *cell, int, int fx, int value, bool replace = true)
	{
		int slot = 0;
		while(slot + 1 < DIV_MAX_EFFECTS && cell[DIV_PAT_FX(slot)] >= 0 && (cell[DIV_PAT_FX(slot)] != fx || !replace)) ++slot;
		cell[DIV_PAT_FX(slot)] = static_cast<short>(fx);
		cell[DIV_PAT_FXVAL(slot)] = static_cast<short>(value);
	}

private:
	short *Row(int chan)
	{
		return sub.pat[chan].getPattern(order, true)->newData[row];
	}
	void FinishRow()
	{
		if(speed != lastSpeed) SetFx(Row(0), FxSpeed, 0x09, speed);
		lastSpeed = speed;
	}
	void NewRow()
	{
		if(order >= 0) FinishRow();
		const bool split = order >= 0 && row > 0 && forceBoundary;
		if(order < 0 || row + 1 >= rowsPerPattern || split)
		{
			if(split && row + 1 < rowsPerPattern) SetFx(Row(0), FxJump, 0x0d, 0);
			if(++order >= maxOrders)
				throw std::runtime_error("The song needs more than 65536 Furnace rows. Use a lower --tick-rate.");
			row = 0;
		} else
			++row;
		forceBoundary = false;
		speed = 1;
	}

	DivSubSong &sub;
	int channels;
	int order = -1, row = 0, speed = 1, lastSpeed = 1;
	bool frameEmpty = true, forceBoundary = false;
};

}  // namespace conv
