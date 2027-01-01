#include "Features/DrawcallLimitFix/Features/Portals/PortalBatch.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalContext.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalViews.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Extensions/PassContext.h"
#include "SceneRenderer/Extensions/SceneResources.h"
#include "SceneRenderer/Gpu/SetupPrograms.h"
#include "SceneRenderer/Render/Resources/Helpers.h"
#include "Utils/Switches.h"

namespace DCLF::Features::Portals
{
	namespace
	{
		const SetupPrograms::Compute kBatchProgram{ "DCLF portal batch", [] {
													   ComputeProgram::Desc desc{ .source = "DrawcallLimitFix/PortalBatchCS.hlsl", .entry = L"Inline", .constantWords = 8 };
													   if (::Switches::On("CS_DCLF_PORTAL_UNIFORM_SCAN"))
														   desc.defines.emplace_back(L"DCLF_PORTAL_UNIFORM_SCAN", L"1");
													   return desc;
												   } };
	}

	std::shared_ptr<Batch> CreateBatch(const Api::SceneResourcesSetup& a_setup, std::string a_name)
	{
		auto batch = std::make_shared<Batch>();
		batch->name = std::move(a_name);
		batch->program = kBatchProgram.Get();
		constexpr std::uint32_t kRoots = 4096;
		const auto buffer = [&](std::uint32_t stride, const char* suffix) {
			return Draws::MakeVersioned(a_setup.StructuredBuffer(kRoots, stride, (batch->name + suffix).c_str(), true), { .extent = { 0, stride, stride } });
		};
		batch->queries = buffer(sizeof(DCLF::Portals::Query), "-queries");
		batch->results = buffer(sizeof(DCLF::Portals::Result), "-results");
		return batch;
	}
}
