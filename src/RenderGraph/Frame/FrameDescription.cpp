#include "RenderGraph/Frame/FrameDescription.h"
#include "Utils/Hash.h"

#include <fmt/format.h>

namespace RenderGraph::Frame
{
	const char* KindName(Kind a_kind)
	{
		switch (a_kind) {
		case Kind::World:
			return "world";
		case Kind::FrozenWorld:
			return "frozen world";
		case Kind::MainMenu:
			return "main menu";
		case Kind::Loading:
			return "loading screen";
		case Kind::Bink:
			return "Bink movie";
		default:
			return "?";
		}
	}

	const char* SegmentName(SegmentId a_segment)
	{
		switch (a_segment) {
		case SegmentId::PreDepth:
			return "pre-depth";
		case SegmentId::PreMain:
			return "pre-main";
		case SegmentId::Deferred:
			return "deferred+water";
		case SegmentId::Water:
			return "water";
		case SegmentId::PostWater:
			return "post-water";
		case SegmentId::Sun:
			return "sun";
		case SegmentId::SunWater:
			return "sun water";
		case SegmentId::Ui:
			return "post+UI";
		default:
			return "?";
		}
	}

	std::uint64_t FieldsHash(const SegmentFields& a_fields)
	{
		// FNV-1a over the fields, one word each.
		Util::Fnv1a fnv;
		const auto mix = [&](std::uint64_t a_word) { fnv.Mix(a_word); };
		mix(a_fields.declared);
		mix(a_fields.graph);
		mix(a_fields.clients);
		mix(a_fields.clientsOn);
		for (std::size_t i = 0; i < a_fields.instances.size(); i += 8) {
			std::uint64_t word = 0;
			for (std::size_t k = 0; k < 8; ++k)
				word |= static_cast<std::uint64_t>(a_fields.instances[i + k]) << (8 * k);
			mix(word);
		}
		mix(a_fields.passes);
		for (const auto word : a_fields.rows)
			mix(word);
		const std::uint64_t hash = fnv.Value();
		return hash ? hash : 1;
	}

	namespace
	{
		void Append(std::string& a_out, const char* a_name, const std::string& a_before, const std::string& a_after)
		{
			if (a_before == a_after)
				return;
			a_out += fmt::format("{}{} {} -> {}", a_out.empty() ? "" : ", ", a_name, a_before, a_after);
		}
	}

	std::string DiffFields(const SegmentFields& a_before, const SegmentFields& a_after)
	{
		std::string out;
		Append(out, "declared", a_before.declared ? "yes" : "no", a_after.declared ? "yes" : "no");
		Append(out, "graph", std::to_string(a_before.graph), std::to_string(a_after.graph));
		Append(out, "clients", std::to_string(a_before.clients), std::to_string(a_after.clients));
		Append(out, "clientsOn", fmt::format("{:#x}", a_before.clientsOn), fmt::format("{:#x}", a_after.clientsOn));
		const auto instances = [](const SegmentFields& a_fields) {
			std::string text;
			for (std::size_t i = 0; i < a_fields.instances.size(); ++i)
				if (a_fields.instances[i])
					text += fmt::format("{}{}:{}", text.empty() ? "" : " ", i, a_fields.instances[i]);
			return text.empty() ? std::string("none") : text;
		};
		Append(out, "instances", instances(a_before), instances(a_after));
		Append(out, "passes", fmt::format("{:#x}", a_before.passes), fmt::format("{:#x}", a_after.passes));
		const auto rows = [](const SegmentFields& a_fields) {
			return fmt::format("{:016x}{:016x}{:016x}{:016x}", a_fields.rows[3], a_fields.rows[2], a_fields.rows[1], a_fields.rows[0]);
		};
		Append(out, "rows", rows(a_before), rows(a_after));
		return out;
	}

	std::string DiffFrame(const Description& a_before, const Description& a_after)
	{
		std::string out;
		Append(out, "kind", KindName(a_before.kind), KindName(a_after.kind));
		Append(out, "capture", a_before.capture ? "yes" : "no", a_after.capture ? "yes" : "no");
		Append(out, "scene draws", a_before.sceneDraws ? "yes" : "no", a_after.sceneDraws ? "yes" : "no");
		return out;
	}
}
