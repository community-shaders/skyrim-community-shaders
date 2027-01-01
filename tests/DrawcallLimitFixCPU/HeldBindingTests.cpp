// A material that is drawn stays drawable while its new textures are imported (HeldBindingRules).
#include "Check.h"
#include "SceneRenderer/Scene/Coordinator/HeldBindingRules.h"

int main()
{
	using namespace SceneRenderer::Scene;
	Require(HeldSlotStep(true, true, true) == SlotStep::Keep, "a drawn material keeps its previous texture while a new one is imported");
	Require(HeldSlotStep(true, true, false) == SlotStep::Empty, "a slot that had no texture reads the null texture meanwhile");
	for (const bool bound : { false, true }) {
		Require(HeldSlotStep(true, false, bound) == SlotStep::Take, "all textures change together once every one is answered");
		Require(HeldSlotStep(false, false, bound) == SlotStep::Take, "a new material takes its answers");
		Require(HeldSlotStep(false, true, bound) == SlotStep::Take, "a new material is not drawn, so it has nothing to keep");
	}
}
