#pragma once

/**
 * @brief CS_REF_WATCH=1: finds references whose count keeps climbing or falling short.
 *
 * TESObjectREFR's count has 10 bits. The 1024th live reference carries into the handle bits: the count reads 0, the handle stops
 * matching, and the next handle lookup's release deletes the object while it is in use.
 */
namespace Diagnostics::RefWatch
{
	/** @brief At kDataLoaded. Does nothing unless CS_REF_WATCH is on. */
	void Install();
}
