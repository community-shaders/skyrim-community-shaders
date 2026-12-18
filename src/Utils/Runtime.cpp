#include "Utils/Runtime.h"

namespace Util::Runtime
{
	std::string Names(Set a_set)
	{
		std::vector<std::string_view> names;
		if (a_set & kSe1597)
			names.push_back("SE 1.5.97");
		if (a_set & kAe1170)
			names.push_back("AE 1.6.1170");
		if (a_set & kAe17104)
			names.push_back("AE 1.7.104");
		if (a_set & kAeGog1179)
			names.push_back("AE 1.6.1179 GOG");
		std::string out;
		for (std::size_t i = 0; i < names.size(); ++i) {
			if (i)
				out += i + 1 == names.size() ? " and " : ", ";
			out += names[i];
		}
		return out.empty() ? std::string("no runtime") : out;
	}

	bool Gate(std::string_view a_port, Set a_checked)
	{
		if (In(a_checked))
			return true;
		logger::info("[{}] not installed: its engine sites are checked on {} only, and this game is {}{}", a_port, Names(a_checked),
			REL::Module::get().version().string("."), REL::Module::IsVR() ? " (VR)" : "");
		return false;
	}
}
