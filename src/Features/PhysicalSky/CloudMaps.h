#pragma once

#include "Features/PhysicalSky/CloudTexture.h"
#include "RenderGraph/Port.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

struct PhysicalSky;

/**
* @brief Physical Sky's cloud map generators, one client at the Prepass anchor ahead of the cloud renderer.
*
* Each manager describes all its steps and gives new values to those that must run. The client's key is these lists and the maps
* that the cloud renderer reads, so a changed step registers the client again. Values wait until a registration holds their list.
* A setup failure is fatal. Render thread throughout.
*/
class CloudMaps : public RenderGraph::Port<CloudMaps>
{
public:
	static constexpr std::string_view kName = "Physical Sky cloud maps";

	/**
	* @brief A map for a manager. The graph holds it while a copy of the pointer lives. Its contents are undefined until a step
	* writes them, so a manager gives it out only with work that writes every texel its readers use. Bind flags become SRV and UAV, and misc flags
	* are dropped. a_d3d11 is for a map that ImGui draws by its D3D11 view.
	*/
	static CloudMap2D MakeTexture2D(const D3D11_TEXTURE2D_DESC& a_desc, const char* a_name, bool a_array = false,
		GraphResources::Export a_d3d11 = GraphResources::Export::None);
	static CloudMap3D MakeTexture3D(const D3D11_TEXTURE3D_DESC& a_desc, const char* a_name);

	/** @brief After the managers made their textures. */
	void Setup(const PhysicalSky& a_feature);

	enum class Program : std::uint32_t
	{
		NdfNoise,
		NdfGenerate,
		MidCloud,
		Cirrus,
		LocalNdf,
		StormNdf,
		Shape,
		ShapeMip,
		Adjustment,
		AdjustmentMip,
		CrossSection,
		Count,
		Mips = Count,  // MipsOf's; the graph's own program
	};

	/** @brief Whose steps. They run in this order, producers before readers. */
	enum class Owner : std::uint32_t
	{
		Noise,
		Ndf,
		Middle,
		Cirrus,
		Local,
		Storm,
		CrossSection,
		Count
	};

	enum class Sampler : std::uint32_t
	{
		WrapLinear,
		ClampLinear,
		Count
	};

	/** @brief One entry of a step's push block, in the shader's resource list order. */
	struct Input
	{
		enum class Kind : std::uint8_t
		{
			Srv,       // one mip or every mip; an empty map reads zero
			Uav,       // one mip or every mip
			UavArray,  // the whole array
			Sampler,
			Latch,  // the step's constants
			Word,
		};
		Kind kind = Kind::Srv;
		CloudTexture texture;
		std::uint32_t mip = UINT32_MAX;  // UINT32_MAX for every mip
		std::uint32_t value = 0;         // the Sampler, or the word

		static Input Srv(CloudTexture a_texture) { return { Kind::Srv, std::move(a_texture) }; }
		static Input SrvMip(CloudTexture a_map, std::uint32_t a_mip) { return { Kind::Srv, std::move(a_map), a_mip }; }
		static Input Uav(CloudTexture a_map, std::uint32_t a_mip = UINT32_MAX) { return { Kind::Uav, std::move(a_map), a_mip }; }
		static Input UavArray(CloudTexture a_map) { return { Kind::UavArray, std::move(a_map) }; }
		static Input SamplerOf(Sampler a_sampler) { return { Kind::Sampler, nullptr, UINT32_MAX, static_cast<std::uint32_t>(a_sampler) }; }
		static Input Latch() { return { Kind::Latch }; }
		static Input Word(std::uint32_t a_value) { return { Kind::Word, nullptr, UINT32_MAX, a_value }; }

		bool Writes() const { return kind == Kind::Uav || kind == Kind::UavArray; }
		bool operator==(const Input&) const = default;
	};

	/** @brief One dispatch. Its name, inputs and size of constants decide its registration. */
	struct Step
	{
		std::string name;  // no other step has it
		Program program = Program::Count;
		std::vector<Input> inputs;
		std::vector<std::byte> constants;  // in cbuffer packing
		std::array<std::uint32_t, 3> groups{ 1, 1, 1 };
		bool due = true;  // false: only listed, as its output needs no new values

		template <class T>
		void Constants(const T& a_value)
		{
			const auto bytes = std::as_bytes(std::span(&a_value, 1));
			constants.assign(bytes.begin(), bytes.end());
		}
	};

	/** @brief A step that makes mips 1 to N-1 of a 2D map from mip 0. */
	static Step MipsOf(std::string a_name, const CloudMap2D& a_map);

	/**
	* @brief Takes all of a manager's steps, in their order. They replace its last list, and maps and files that no list names are let go.
	* The due ones run together once a registration holds the list. A step writes its whole output, so only its newest values run.
	* A step that writes to a file texture is fatal.
	*/
	void Submit(Owner a_owner, std::vector<Step> a_steps);

	/** @brief A map for a pass of another client. Empty until a registration holds it and a step wrote it. */
	static FrameAnchors::Texture Registered(const CloudTexture& a_map);

	/** @brief At the feature's Prepass, after the managers updated. */
	void EndFrame();

	/** @brief Whether no step of a manager waits to run, so its maps hold what it asked for. */
	bool Idle(Owner a_owner) const;

	~CloudMaps();

	struct Impl;

private:
	friend class RenderGraph::Port<CloudMaps>;
	CloudMaps();

	std::shared_ptr<Impl> impl;
};
