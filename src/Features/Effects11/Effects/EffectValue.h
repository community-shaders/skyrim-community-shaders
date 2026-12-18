#pragma once

#include <Effects11/d3dx11effect.h>
#include <ORGModuleServices/Fx/FxValues.h>

#include <cstdint>

/**
 * @brief One uniform of an effect, by name: FX11's variable on the D3D11 path, the FX value store
 * (org::services::fx::Values) in graph mode, where FX11 never compiles the effect. The calls mirror FX11's AsScalar/AsVector
 * accessors, and each returns false when the variable is missing or of another kind, as FX11's invalid variables do.
 * Valid while its effect is loaded (Effect::Unload drops both stores).
 */
class EffectValue
{
public:
	EffectValue() = default;
	explicit EffectValue(ID3DX11EffectVariable* a_variable) :
		fx11(a_variable && a_variable->IsValid() ? a_variable : nullptr) {}
	explicit EffectValue(org::services::fx::ValueRef a_value) :
		graph(a_value) {}

	bool IsValid() const { return fx11 || graph.IsValid(); }
	explicit operator bool() const { return IsValid(); }

	bool SetFloat(float a_value) const
	{
		if (fx11) {
			auto* scalar = fx11->AsScalar();
			return scalar->IsValid() && SUCCEEDED(scalar->SetFloat(a_value));
		}
		return graph.SetFloat(a_value);
	}
	bool SetInt(int a_value) const
	{
		if (fx11) {
			auto* scalar = fx11->AsScalar();
			return scalar->IsValid() && SUCCEEDED(scalar->SetInt(a_value));
		}
		return graph.SetInt(a_value);
	}
	bool SetBool(bool a_value) const
	{
		if (fx11) {
			auto* scalar = fx11->AsScalar();
			return scalar->IsValid() && SUCCEEDED(scalar->SetBool(a_value));
		}
		return graph.SetBool(a_value);
	}
	bool GetFloat(float& a_value) const
	{
		if (fx11) {
			auto* scalar = fx11->AsScalar();
			return scalar->IsValid() && SUCCEEDED(scalar->GetFloat(&a_value));
		}
		return graph.GetFloat(a_value);
	}
	bool GetInt(int& a_value) const
	{
		if (fx11) {
			auto* scalar = fx11->AsScalar();
			return scalar->IsValid() && SUCCEEDED(scalar->GetInt(&a_value));
		}
		return graph.GetInt(a_value);
	}
	bool GetBool(bool& a_value) const
	{
		if (fx11) {
			auto* scalar = fx11->AsScalar();
			return scalar->IsValid() && SUCCEEDED(scalar->GetBool(&a_value));
		}
		return graph.GetBool(a_value);
	}
	/** @brief Writes the type's components (3 for a float3). */
	bool SetFloatVector(const float* a_values) const
	{
		if (fx11) {
			auto* vector = fx11->AsVector();
			return vector->IsValid() && SUCCEEDED(vector->SetFloatVector(a_values));
		}
		return graph.SetFloatVector(a_values);
	}
	bool GetFloatVector(float* a_values) const
	{
		if (fx11) {
			auto* vector = fx11->AsVector();
			return vector->IsValid() && SUCCEEDED(vector->GetFloatVector(a_values));
		}
		return graph.GetFloatVector(a_values);
	}
	bool SetRawValue(const void* a_data, std::uint32_t a_offset, std::uint32_t a_count) const
	{
		if (fx11)
			return SUCCEEDED(fx11->SetRawValue(a_data, a_offset, a_count));
		return graph.SetRawValue(a_data, a_offset, a_count);
	}
	bool GetRawValue(void* a_data, std::uint32_t a_offset, std::uint32_t a_count) const
	{
		if (fx11)
			return SUCCEEDED(fx11->GetRawValue(a_data, a_offset, a_count));
		return graph.GetRawValue(a_data, a_offset, a_count);
	}

	/** @brief The FX11 variable, on the D3D11 path only (textures bind through it); null in graph mode. */
	ID3DX11EffectVariable* Fx11() const { return fx11; }

private:
	ID3DX11EffectVariable* fx11 = nullptr;
	org::services::fx::ValueRef graph;
};
