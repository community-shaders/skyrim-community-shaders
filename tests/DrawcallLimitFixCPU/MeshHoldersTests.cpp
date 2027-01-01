// Which geometries are compared after another plugin released a mesh, in every order the release, the captures and the reports can
// arrive in (MeshHolders). Meshes and geometries are keys.
#include "Check.h"
#include "SceneRenderer/Scene/Model/MeshHolders.h"

#include <cstdint>
#include <utility>
#include <vector>

namespace
{
	using SceneRenderer::MeshHolders;
	using Keys = std::vector<const void*>;

	const void* Key(std::uintptr_t a_index) { return reinterpret_cast<const void*>(a_index * 16); }

	// In address order, as Take gives them.
	const void* const kA = Key(1);
	const void* const kB = Key(2);
	const void* const kC = Key(3);
	const void* const kOld = Key(10);
	const void* const kNew = Key(11);
	const void* const kOther = Key(12);

	/** @brief kA and kB draw kOld, kC draws kOther. */
	MeshHolders Started()
	{
		MeshHolders holders;
		holders.Start([](auto&& a_add) {
			a_add(kA, kOld);
			a_add(kB, kOld);
			a_add(kC, kOther);
		});
		return holders;
	}

	void NothingBeforeTheStart()
	{
		MeshHolders holders;
		holders.Move(kA, nullptr, kOld);
		Require(!holders.On() && holders.Meshes() == 0, "no list is kept before the first release");
		Require(holders.Take().empty(), "nothing to compare");
	}

	void AReleaseNamesTheHolders()
	{
		auto holders = Started();
		holders.Release(kOld, 5);
		holders.Release(kOld, 6);
		Require(holders.Take() == Keys{ kA, kB }, "each geometry on the mesh once, and no other");
		Require(holders.Take().empty(), "they are taken once");
		holders.Release(kNew, 7);
		Require(holders.Take().empty(), "a mesh no geometry draws names none");
	}

	void AReportedSwap()
	{
		// The report's update came first, so the geometry's record has the new mesh by the release.
		auto holders = Started();
		holders.Move(kA, kOld, kNew);
		holders.Release(kOld, 5);
		Require(holders.Take() == Keys{ kB }, "a geometry that moved on is not a holder of the old mesh");
	}

	void ALateCapture()
	{
		auto holders = Started();
		holders.Release(kOld, 5);
		(void)holders.Take();
		holders.Settle(5);
		holders.Move(kC, kOther, kOld);
		Require(holders.Take() == Keys{ kC }, "a capture that still has the old mesh is compared");
		holders.Settle(6);
		Require(holders.Released() == 0, "no capture that old can come any more");
		holders.Move(kC, kOld, kOther);
		holders.Move(kC, kOther, kOld);
		Require(holders.Take().empty(), "the address may be another mesh's by now");
	}

	void GeometriesThatLeft()
	{
		auto holders = Started();
		holders.Move(kA, kOld, nullptr);
		holders.Move(kB, kOld, nullptr);
		Require(holders.Meshes() == 1, "a mesh with no geometry is not listed");
		holders.Release(kOld, 5);
		Require(holders.Take().empty(), "a geometry that left is not named");
	}
}

int main()
{
	NothingBeforeTheStart();
	AReleaseNamesTheHolders();
	AReportedSwap();
	ALateCapture();
	GeometriesThatLeft();
}
