#include "WaterEffects.h"

#include "RenderGraph/FileTexture.h"

void WaterEffects::SetupResources()
{
	graphCaustics = RenderGraph::PublishFileTexture("Data\\Shaders\\WaterEffects\\watercaustics.dds", kCausticsId);
}

bool WaterEffects::HasShaderDefine(RE::BSShader::Type)
{
	return true;
}
