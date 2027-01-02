#pragma once

#include "Utils/Align.h"

#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>
#include <vector>

namespace RE
{
	class GTexture;
}

namespace RenderGraph::Engine::Scaleform
{
	/** @brief A GRenderer call in the UI stream (UiStream.h). Its arguments are UiArgs' struct for it. Copied data lies in the payload. */
	enum class UiOp : std::uint8_t
	{
		BeginDisplay,  // payload: BeginDisplayArgs
		EndDisplay,
		SetMatrix,      // payload: float[6]
		SetUserMatrix,  // payload: float[6]
		SetCxform,      // payload: float[8]
		PushBlendMode,
		PopBlendMode,
		SetPerspective3D,  // payload: float[16]
		SetView3D,         // payload: float[16]
		SetWorld3D,        // payload: float[16], or none for null
		SetVertexData,     // payload: the array
		SetIndexData,      // payload: the array
		DrawIndexedTriList,
		DrawLineStrip,
		LineStyleDisable,
		LineStyleColor,
		FillStyleDisable,
		FillStyleColor,
		FillStyleBitmap,   // payload: FillTexture
		FillStyleGouraud,  // payload: FillTexture[2]
		DrawBitmaps,       // payload: BitmapDesc[count] then float[6]; key = texture
		BeginSubmitMask,
		EndSubmitMask,
		DisableMask,
		DrawBlurRect,         // payload: float[4] source, float[4] dest, BlurFilterParams; key = source
		DrawColorMatrixRect,  // payload: float[4] source, float[4] dest, float[20]; key = source
		PushRenderTarget,     // payload: float[4] frame; key = the target's texture
		PopRenderTarget,
		Texture,       // key = the texture
		ForeignLayer,  // other plugins' draws (ForeignDraws::CutUiLayer), drawn under the display that follows
	};

	namespace UiArgs
	{
		struct Display
		{
			std::int32_t targets;  // the index in the stream's targets, or -1
			bool videoModeSet;
			bool readsEngineTargets;  // the replay reads the targets the engine bound
		};
		struct Mode
		{
			std::int32_t mode;
		};
		struct Colour
		{
			std::uint32_t colour;
		};
		struct Array
		{
			std::int32_t count, format;
			bool present;  // false for a null array
		};
		struct Triangles
		{
			std::int32_t base, start, triangles;
		};
		struct Lines
		{
			std::int32_t base, lines;
		};
		struct Gouraud
		{
			std::int32_t type;
			bool texture0, texture1, texture2;  // which textures the call gave
		};
		struct Bitmaps
		{
			std::int32_t count;
		};
		struct Size
		{
			std::uint32_t width, height;
		};
		struct TextureInfo
		{
			std::uint32_t info;  // the index in the stream's textures
		};
		struct Layer
		{
			std::int32_t layer;
		};

		template <UiOp Op>
		struct Of;
		// clang-format off
		template <> struct Of<UiOp::BeginDisplay> { using Type = Display; };
		template <> struct Of<UiOp::PushBlendMode> { using Type = Mode; };
		template <> struct Of<UiOp::SetVertexData> { using Type = Array; };
		template <> struct Of<UiOp::SetIndexData> { using Type = Array; };
		template <> struct Of<UiOp::DrawIndexedTriList> { using Type = Triangles; };
		template <> struct Of<UiOp::DrawLineStrip> { using Type = Lines; };
		template <> struct Of<UiOp::LineStyleColor> { using Type = Colour; };
		template <> struct Of<UiOp::FillStyleColor> { using Type = Colour; };
		template <> struct Of<UiOp::FillStyleGouraud> { using Type = Gouraud; };
		template <> struct Of<UiOp::DrawBitmaps> { using Type = Bitmaps; };
		template <> struct Of<UiOp::BeginSubmitMask> { using Type = Mode; };
		template <> struct Of<UiOp::PushRenderTarget> { using Type = Size; };
		template <> struct Of<UiOp::Texture> { using Type = TextureInfo; };
		template <> struct Of<UiOp::ForeignLayer> { using Type = Layer; };
		// clang-format on
	}

	struct UiCommand
	{
		UiOp op{};
		std::array<std::byte, 12> args{};
		const RE::GTexture* key = nullptr;
		std::uint32_t payload = 0;  // byte offset in the stream's payload
		std::uint32_t size = 0;

		template <UiOp Op>
		void Set(const typename UiArgs::Of<Op>::Type& a_args)
		{
			using Args = typename UiArgs::Of<Op>::Type;
			static_assert(std::is_trivially_copyable_v<Args> && sizeof(Args) <= sizeof(args));
			assert(op == Op);
			std::memcpy(args.data(), &a_args, sizeof(Args));
		}

		template <UiOp Op>
		typename UiArgs::Of<Op>::Type Get() const
		{
			assert(op == Op);
			typename UiArgs::Of<Op>::Type out;
			std::memcpy(&out, args.data(), sizeof(out));
			return out;
		}
	};

	struct UiCommandList
	{
		std::vector<UiCommand> commands;
		std::vector<std::byte> payload;

		/** @brief Appends a_size bytes, 16-byte aligned, and returns their offset. */
		std::uint32_t Append(const void* a_bytes, std::size_t a_size)
		{
			const std::size_t offset = Util::AlignUp<std::size_t>(payload.size(), 16);
			payload.resize(offset + a_size);
			if (a_size)
				std::memcpy(payload.data() + offset, a_bytes, a_size);
			return static_cast<std::uint32_t>(offset);
		}

		const std::byte* At(const UiCommand& a_command) const { return payload.data() + a_command.payload; }

		/** @brief Appends a command with a_size bytes of payload. The reference holds until the next one is added. */
		UiCommand& Add(UiOp a_op, const void* a_bytes = nullptr, std::size_t a_size = 0)
		{
			UiCommand command{ .op = a_op };
			if (a_size) {
				command.payload = Append(a_bytes, a_size);
				command.size = static_cast<std::uint32_t>(a_size);
			}
			commands.push_back(command);
			return commands.back();
		}

		template <UiOp Op>
		UiCommand& Add(const typename UiArgs::Of<Op>::Type& a_args, const void* a_bytes = nullptr, std::size_t a_size = 0)
		{
			auto& command = Add(Op, a_bytes, a_size);
			command.template Set<Op>(a_args);
			return command;
		}
	};
}
