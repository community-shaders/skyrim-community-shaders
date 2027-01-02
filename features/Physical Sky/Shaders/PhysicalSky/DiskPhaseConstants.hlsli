// Included by DiskPhaseLut.cs.hlsl and Features/PhysicalSky.h.
// DropletPhase; DiskRadii xyz are Sun, Masser, Secunda; PhaseParameters are cirrus forward/backward g, aerosol g, vanilla cloud forward g.
#define DISK_PHASE_FIELDS(M, A) M(float4, DropletPhase) M(float4, DiskRadii) M(float4, PhaseParameters)
