// The UI command stream's payloads: aligned copies of the caller's arrays.
#include "Check.h"
#include "EnginePorts/Scaleform/UiCommand.h"

#include <cstdint>
#include <cstring>

using namespace RenderGraph::Engine::Scaleform;

namespace
{
	void PayloadsAreCopiedAndAligned()
	{
		UiCommandList list;
		std::uint8_t vertices[5]{ 1, 2, 3, 4, 5 };
		float matrix[6]{ 1.0f, 2.0f, 3.0f, 4.0f, 5.0f, 6.0f };
		list.Add<UiOp::SetVertexData>({ .count = 5, .format = 2, .present = true }, vertices, sizeof(vertices));
		list.Add(UiOp::SetMatrix, matrix, sizeof(matrix));
		// The caller's arrays may change once the call returns.
		vertices[0] = 9;
		matrix[0] = 9.0f;
		const auto& first = list.commands[0];
		const auto& second = list.commands[1];
		Check(first.size == 5 && list.At(first)[0] == std::byte{ 1 } && list.At(first)[4] == std::byte{ 5 }, "the array's bytes");
		float copied[6]{};
		std::memcpy(copied, list.At(second), sizeof(copied));
		Check(second.size == sizeof(matrix) && copied[0] == 1.0f && copied[5] == 6.0f, "the matrix's bytes");
		Check(first.payload % 16 == 0 && second.payload % 16 == 0, "payloads start at 16 bytes");
		const auto array = first.Get<UiOp::SetVertexData>();
		Check(array.count == 5 && array.format == 2 && array.present, "the array's arguments");
		list.Add(UiOp::SetWorld3D);
		Check(list.commands.back().size == 0, "a null matrix has no payload");
	}
}

int main()
{
	PayloadsAreCopiedAndAligned();
	return failures ? 1 : 0;
}
