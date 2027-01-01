// The texture streaming policy's pure functions (src/TextureStreaming/Policy.h) over a small controller: ticks, window builds that
// land late, and a holder that pins.
#include "Check.h"
#include "EnginePorts/Textures/ImportRetry.h"
#include "EnginePorts/Textures/ReadableFormat.h"
#include "EnginePorts/Textures/SlotView.h"
#include "TextureStreaming/Policy.h"

#include <algorithm>
#include <cmath>
#include <deque>

namespace
{
	using namespace TextureStreaming::Policy;

	constexpr std::uint32_t kBase = 5;

	struct Texture
	{
		std::uint32_t resident = kNoWindow;
		std::uint32_t demand = kBase;
		bool pinned = false;
		Pace pace;
		std::deque<std::uint32_t> builds;  // asked for, not there yet

		void Land()
		{
			if (builds.empty())
				return;
			const auto top = builds.front();
			builds.pop_front();
			if (Shows(pinned, resident, top))
				resident = top;
		}
		void Tick()
		{
			const std::uint32_t wanted = pinned ? 0 : demand;
			if (builds.empty() && Decide(resident, wanted, pace) != Action::None)
				builds.push_back(wanted);
		}
		// Whether the holder can draw.
		bool Pin()
		{
			pinned = true;
			if (resident == 0)
				return true;
			builds.push_back(0);
			return false;
		}
	};

	// A full window nobody on screen wants goes back to the base, unless it is pinned.
	void UnwantedWindowShrinks()
	{
		Texture texture{ .resident = 0 };
		for (std::uint32_t tick = 0; tick < 2 * kDowngradeTicks; ++tick, texture.Land())
			texture.Tick();
		CHECK(texture.resident == kBase);
	}

	// A pin holds whatever was resident and whatever was on its way when it was made: once its holder can draw, it always can.
	void PinHolds()
	{
		for (std::uint32_t resident = 0; resident <= kBase; ++resident)
			for (std::uint32_t before = 0; before < 2 * kDowngradeTicks; ++before) {
				Texture texture{ .resident = resident };
				for (std::uint32_t tick = 0; tick < before; ++tick) {
					texture.Land();
					texture.Tick();
				}
				bool drew = texture.Pin();
				for (std::uint32_t tick = 0; tick < 3 * kDowngradeTicks; ++tick) {
					texture.Tick();
					texture.Land();
					const bool draws = texture.resident == 0;
					CHECK(draws || !drew);
					drew = draws;
				}
				CHECK(drew);
			}
	}

	// The first window is shown whatever its size, or a pinned texture would have none at all.
	void FirstWindowShows()
	{
		CHECK(Shows(true, kNoWindow, kBase));
		CHECK(Shows(true, kBase, 0));
		CHECK(!Shows(true, 0, kBase));
		CHECK(Shows(false, 0, kBase));
	}

	// The windows take what is left under the aim, keep a tenth of the budget when nothing is, and never pass the highest share or the cap.
	void AllowanceKeepsToTheTarget()
	{
		Room room{ .budget = 1000, .aim = 780, .highest = 920 };
		CHECK(Allowance(room, 500) == 280);
		CHECK(Allowance(room, 700) == 100);
		CHECK(Allowance(room, 800) == 100);
		CHECK(Allowance(room, 860) == 60);
		CHECK(Allowance(room, 950) == 0);
		room.cap = 600;
		CHECK(Allowance(room, 500) == 100);
		CHECK(Allowance(room, 400) == 200);
		CHECK(Allowance(room, 620) == 0);
		room.cap = 5000;
		CHECK(Allowance(room, 500) == 280);
	}

	void BaseKeepsBothSidesPresent()
	{
		CHECK(BaseTop(2048, 2048, 12, 128) == 4);
		CHECK(BaseTop(1024, 256, 11, 128) == 2);  // 256x64, not 128x32
		CHECK(BaseTop(256, 1024, 11, 64) == 2);
		CHECK(BaseTop(1024, 32, 11, 128) == 3);    // absent at any size
		CHECK(BaseTop(1000, 1000, 10, 128) == 1);  // 250 is not whole blocks
	}

	void InsideIsNotNear()
	{
		CHECK(InsideSphere(11999.0f, 12000.0f));
		CHECK(!InsideSphere(12001.0f, 12000.0f));
	}

	// Grass's floor: at 1440p a large texture keeps about a plant's height in texels, and feedback may ask for more.
	void GrassFloorIsModest()
	{
		constexpr float k = 1300.0f;
		const float floor = FootprintAtRadii(4.0f, k, 1.0f);
		CHECK(TopForFootprint(8192, floor, 6) == 3);
		CHECK(TopForFootprint(4096, floor, 5) == 2);
		CHECK(TopForFootprint(256, floor, 1) == 0);
		CHECK(FootprintAtRadii(1.0f, k, 1.0f) < floor);
	}

	// A file that can't be read is given up, a window there was no room for never is. Either way nobody waits for it forever.
	void LackOfRoomIsNotGivenUp()
	{
		FailedLoads window;
		for (std::uint32_t i = 1; i <= kMaxLoadTries * 3; ++i) {
			CHECK(window.Add(LoadFailure::Window, 0) == i);
			CHECK(!window.GaveUp() && window.StopWaiting() == (i >= kMaxLoadTries));
		}
		// One that is shown ends the row.
		CHECK(window.Waits(1));
		CHECK(window.End() && !window.Count() && !window.StopWaiting() && !window.Waits(1) && !window.End());
		FailedLoads file;
		file.Add(LoadFailure::Window, 0);
		for (std::uint32_t i = 1; i <= kMaxLoadTries; ++i) {
			CHECK(!file.GaveUp());
			file.Add(LoadFailure::File, 0);
		}
		CHECK(file.GaveUp() && file.StopWaiting());
		CHECK(file.End() && !file.GaveUp());
		// Each wait is twice the last, up to the longest.
		std::int64_t now = 0, wait = kFirstLoadWaitMs;
		for (std::uint32_t i = 0; i <= kLoadWaitDoublings + 1; ++i) {
			file.Add(LoadFailure::File, now);
			CHECK(file.Waits(now + wait - 1) && !file.Waits(now + wait));
			now += wait;
			wait = std::min(wait * 2, kFirstLoadWaitMs << kLoadWaitDoublings);
		}
		CHECK(file.GaveUp());
	}

	// An object waits for a texture that is tried again, and is drawn with the empty texture once it is given up.
	void OnlyGivenUpImportsReadTheEmptyTexture()
	{
		using DCLF::FailedImportAnswer;
		using DCLF::ImportRetry;
		using Util::Answer;
		FailedLoads file;
		const auto answer = [&](ImportRetry a_retry) { return FailedImportAnswer(a_retry, !file.GaveUp()); };
		for (std::uint32_t i = 1; i <= kMaxLoadTries; ++i) {
			CHECK(answer(ImportRetry::Contents) == Answer::Failed);
			file.Add(LoadFailure::File, 0);
		}
		CHECK(answer(ImportRetry::Contents) == Answer::Never);
		// A lack of room passes whatever the file does, and a refusal for good never does.
		CHECK(answer(ImportRetry::Room) == Answer::Failed && answer(ImportRetry::Never) == Answer::Never);
		file.End();
		CHECK(answer(ImportRetry::Contents) == Answer::Failed && answer(ImportRetry::Never) == Answer::Never);
	}

	// A window's description is the file's own, so a file with an odd size or too many mips is loaded whole.
	void OddFilesDoNotStream()
	{
		CHECK(FileStreams(2048, 1024, 12));
		CHECK(FileStreams(2048, 1024, 3));
		CHECK(!FileStreams(2048, 1024, 13));
		CHECK(!FileStreams(2050, 1024, 12));
		CHECK(!FileStreams(2048, 1022, 12));
		CHECK(!FileStreams(2047, 2047, 11));
		CHECK(!FileStreams(2048, 0, 12));
	}

	// What can't be read as it is becomes a format every device samples, and nothing is converted to another colour space.
	void ConvertedFormatsKeepTheirColourSpace()
	{
		using RenderGraph::Engine::Textures::IsPackedFormat, RenderGraph::Engine::Textures::ReadableFormatOf;
		CHECK(ReadableFormatOf(DXGI_FORMAT_B8G8R8X8_UNORM) == DXGI_FORMAT_R8G8B8A8_UNORM);
		CHECK(ReadableFormatOf(DXGI_FORMAT_B8G8R8X8_UNORM_SRGB) == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
		CHECK(ReadableFormatOf(DXGI_FORMAT_B4G4R4A4_UNORM) == DXGI_FORMAT_R8G8B8A8_UNORM);
		CHECK(IsPackedFormat(DXGI_FORMAT_R8G8_B8G8_UNORM) && ReadableFormatOf(DXGI_FORMAT_R8G8_B8G8_UNORM) == DXGI_FORMAT_R8G8B8A8_UNORM);
		CHECK(IsPackedFormat(DXGI_FORMAT_G8R8_G8B8_UNORM) && ReadableFormatOf(DXGI_FORMAT_G8R8_G8B8_UNORM) == DXGI_FORMAT_R8G8B8A8_UNORM);
		CHECK(!IsPackedFormat(DXGI_FORMAT_R8G8B8A8_UNORM));
		CHECK(ReadableFormatOf(DXGI_FORMAT_R8G8B8A8_UINT) == DXGI_FORMAT_UNKNOWN && ReadableFormatOf(DXGI_FORMAT_NV12) == DXGI_FORMAT_UNKNOWN);
	}

	// A game slot reads one slice of an array and one cube of a cube array, through the view's own format and mips.
	void SlotsReadOneSliceOrCube()
	{
		using RenderGraph::Engine::Textures::SlotViewOf;
		D3D11_SHADER_RESOURCE_VIEW_DESC view{};
		view.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
		view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
		view.Texture2DArray = { .MostDetailedMip = 1, .MipLevels = 3, .FirstArraySlice = 2, .ArraySize = 4 };
		auto slot = SlotViewOf(view);
		CHECK(slot && slot->firstSlice == 2 && slot->slices == 1 && slot->desc.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D);
		CHECK(slot && slot->desc.Format == view.Format && slot->desc.Texture2D.MostDetailedMip == 1 && slot->desc.Texture2D.MipLevels == 3);
		view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBEARRAY;
		view.TextureCubeArray = { .MostDetailedMip = 0, .MipLevels = 5, .First2DArrayFace = 6, .NumCubes = 2 };
		slot = SlotViewOf(view);
		CHECK(slot && slot->firstSlice == 6 && slot->slices == 6 && slot->desc.ViewDimension == D3D11_SRV_DIMENSION_TEXTURECUBE && slot->desc.TextureCube.MipLevels == 5);
		view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE3D;
		CHECK(!SlotViewOf(view));
		view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMS;
		CHECK(!SlotViewOf(view));
	}
}

int main()
{
	SlotsReadOneSliceOrCube();
	ConvertedFormatsKeepTheirColourSpace();
	OddFilesDoNotStream();
	LackOfRoomIsNotGivenUp();
	OnlyGivenUpImportsReadTheEmptyTexture();
	GrassFloorIsModest();
	BaseKeepsBothSidesPresent();
	InsideIsNotNear();
	AllowanceKeepsToTheTarget();
	UnwantedWindowShrinks();
	PinHolds();
	FirstWindowShows();
}
