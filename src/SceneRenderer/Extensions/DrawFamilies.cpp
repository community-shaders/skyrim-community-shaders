#include "SceneRenderer/Extensions/DrawFamilies.h"
#include "SceneRenderer/Extensions/Refuse.h"
#include "SceneRenderer/Render/Internal.h"

namespace SceneRenderer::Extensions
{
	namespace
	{
		// Written only during InstallFeatures.
		DrawFamilySet drawFamilies;
		std::array<DrawFamilyFaceLayout, kDrawFamilies> drawFamilyFacePlaces;
		std::uint32_t drawFamilyFaceBytes = (Draws::kViewBlockBytes + 255u) & ~255u;
	}

	void ResolveDrawFamilies(const DrawFamilySet& a_registered)
	{
		drawFamilies = a_registered;
		std::uint32_t faceValues = Draws::kViewBlockBytes;
		for (std::size_t f = 0; f < kDrawFamilies; ++f) {
			if (drawFamilies[f].family == Api::DrawFamily::Count)
				Refuse("no feature registered draw family {}", f);
			// A family with faces places its row and list header after the face block and earlier families.
			if (const auto& faces = drawFamilies[f].faces; faces.face) {
				drawFamilyFacePlaces[f] = { faceValues, faceValues + faces.rowBytes };
				faceValues += faces.rowBytes + faces.headerBytes;
			}
		}
		drawFamilyFaceBytes = (faceValues + 255u) & ~255u;
	}

	const DrawFamilySet& DrawFamilies() { return drawFamilies; }

	Api::DrawFamily DrawFamilyOfShader(std::uint8_t a_shaderType)
	{
		for (const auto& family : drawFamilies)
			if (family.program.shaderType == a_shaderType)
				return family.family;
		return Api::DrawFamily::Count;
	}

	const DrawFamilyFaceLayout& DrawFamilyFacePlace(std::size_t a_family) { return drawFamilyFacePlaces[a_family]; }

	std::uint32_t DrawFamilyFaceBytes() { return drawFamilyFaceBytes; }

	void ServeDrawFamilies(std::uint32_t a_frame)
	{
		const Api::DrawFamilyFrame frame{ a_frame };
		for (const auto& family : drawFamilies)
			if (family.frame.serve)
				family.frame.serve(frame);
	}
}
