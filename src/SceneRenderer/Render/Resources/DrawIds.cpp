#include "SceneRenderer/Render/Resources/Helpers.h"

#include "SceneRenderer/Render/Resources/DrawIds.h"

#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Variables.h"
#include "SceneRenderer/Gpu/Pipelines/FoliageVisibility.h"
#include "SceneRenderer/Render/DrawFamilies/FamilySlots.h"
#include "SceneRenderer/Render/Readback/FoliageDemand.h"
#include "SceneRenderer/Render/Resources/FoliageLayout.h"
#include "SceneRenderer/Render/Resources/TableSizes.h"

namespace SceneRenderer::Draws
{
	using namespace ::RenderGraph::Frame;

	namespace
	{
		// The Z-prepass draws into the target with the main depth, so it has the main depth's size.
		Dependencies ScreenAndExterior() { return DependsOn(Vars::DisplaySize(), Vars::RenderSize(), Vars::Interior()); }

		D3D11_BUFFER_DESC WordsDesc(std::uint32_t a_words)
		{
			D3D11_BUFFER_DESC desc{};
			desc.ByteWidth = a_words * sizeof(std::uint32_t);
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			desc.StructureByteStride = sizeof(std::uint32_t);
			return desc;
		}
	}

	DeclaredTexture2D DeclareDrawIds()
	{
		auto ids = DeclareTexture2D("cs.dclf.draw-ids", DependsOn(Vars::DisplaySize(), Vars::RenderSize()), [](const Inputs& a_in) {
				const auto size = Vars::WorldSize(a_in);
				return D3D11_TEXTURE2D_DESC{ .Width = size.width, .Height = size.height, .MipLevels = 1, .ArraySize = 1, .Format = kFamilyIdFormat, .SampleDesc = { .Count = 1 },
					.Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE }; }, ::GraphResources::Options{ .lifetime = ::GraphResources::Lifetime::Persistent }, ExistsWhen(DependsOn(Vars::Interior()), [](const Inputs& a_in) { return !a_in.Get(Vars::Interior()); }));
		if (!ids || !*ids)
			::RenderGraph::Fatal("Drawcall Limit Fix", "the ID target could not be made");
		return ids;
	}

	std::shared_ptr<const FoliageBuffers> MakeFoliageBuffers(std::uint32_t a_objects)
	{
		if (!FoliageVisibility::Supported())
			return nullptr;
		using namespace FoliageLayout;
		const ::GraphResources::Options options{ .lifetime = ::GraphResources::Lifetime::Persistent, .versioned = true };
		const auto fixed = [&](const char* a_name, std::uint32_t a_words) {
			return DeclareBuffer(a_name, DependsOn(Vars::Interior()), [a_words](const Inputs& a_in) { return WordsDesc(a_in.Get(Vars::Interior()) ? 1u : a_words); }, options);
		};
		const auto sized = [&](const char* a_name, std::uint32_t (*a_words)(std::uint32_t, std::uint32_t)) {
			return DeclareBuffer(a_name, ScreenAndExterior(), [a_words](const Inputs& a_in) {
				const auto size = Vars::WorldSize(a_in);
				return WordsDesc(a_in.Get(Vars::Interior()) ? 1u : a_words(size.width, size.height)); }, options);
		};
		auto made = std::make_shared<FoliageBuffers>();
		made->records = fixed("cs.dclf.foliage-records", kNumbers * kRecordBytes / 4);
		// No copy into a new version: the pose pass writes the vertices each frame. The raster draws take an object without room.
		made->demand = std::make_shared<FoliageDemand>();
		constexpr std::uint32_t groupBytes = kPoseGroupVertices * kPosedBytes;
		made->posed = MakeVersioned(CreateWords(TableSizes::kPoseGroupStep * groupBytes / 4, true, "cs.dclf.foliage-posed"),
			{ .extent = { 0, groupBytes, 4 }, .policy = TableSizes::kPosedFoliage.Growth(), .shrink = TableSizes::kPosedFoliage.Shrink() });
		made->tables = sized("cs.dclf.foliage-tables", [](std::uint32_t a_width, std::uint32_t a_height) { return kLights / 4 + LightGroups(a_width, a_height) * 2; });
		made->pixels = sized("cs.dclf.foliage-pixels", [](std::uint32_t a_width, std::uint32_t a_height) { return std::max(a_width * a_height, 1u); });
		made->numbers = MakeVersioned(CreateWords(a_objects, true, "cs.dclf.foliage-numbers"), { .extent = { 0, 4, 4 } });
		return made;
	}

	bool HasFoliageBuffers(const org::PassPrepareContext& a_preparation, const org::DeclaredViewToken& a_records)
	{
		return a_records.layout && a_preparation.Describe(a_records).buffer.sizeBytes >= std::uint64_t(FoliageLayout::kNumbers) * FoliageLayout::kRecordBytes;
	}
}
