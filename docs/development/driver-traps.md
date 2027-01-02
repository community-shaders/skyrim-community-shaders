# Driver traps

Driver faults that decide how code around the GPU must be written. The code would be right by the API's rules without these precautions, and no validation
layer asks for them. Faults in how a driver compiles a shader are in [shader-rules.md](./shader-rules.md). Faults that BasicRHI
handles completely are explained in its code, at the workaround.

Two habits of the drivers are behind most of them. A create or a free can leave work behind that runs later, when the object is already gone for us. And
the driver compiles better versions of a shader while the game runs and swaps them in, so a fault can come and go with the CPU's load.

## Never create an image only to ask about it (NVIDIA, Vulkan)

`vkCreateImage` leaves GPU work behind, which runs with a later submission even if the image is destroyed by then. With a full card it can write to memory that
the driver has freed, and the device is lost. Ask for the size with `GetResourceAllocationInfo`, and decide whether a texture fits before you create
it. The fault address belongs to none of our resources.

## A size change must keep descriptor slots (NVIDIA, D3D12)

The driver can build a texture's descriptor index into a shader, and go on using it after our lists push a new one. So a texture that is made again for
another size takes the slots of the one it replaces. Textures that are declared (`DeclareTexture2D`) get this by themselves. A transient that a pass registers
on its own does not, so don't make one at the render size that way. `OpenRenderGraph/DriverWorkarounds.h` has the details and the switch that turns the
workaround off, to test a later driver.

## Don't submit or record past BasicRHI

- **Submitting (NVIDIA, D3D12).** The graph submits recorded lists again. In one call behind other lists, that can stop the queue for good, with an
  idle GPU and no device loss. BasicRHI splits such calls. A library that calls `ExecuteCommandLists` itself must not get lists that are kept.
- **Buffer barriers (NVIDIA, Vulkan).** After a barrier to shader reads alone, a shader can still read data one frame old. BasicRHI
  adds memory reads to them. A barrier that other code records needs the same.

## Don't free driver memory on a frame's path (NVIDIA)

A free holds a lock that command recording needs on every thread, and can take milliseconds. BasicRHI queues the frees, and the render thread runs them
while it waits anyway (`src/RenderGraph/Native/FreeSlice.h`).

## Memory use stops at the budget (AMD, Windows)

The driver never reports more use than the budget, so a card that is far too full looks exactly full. Don't work out other programs' share or the free
memory from that number. Count our own memory from the allocator.

## Adding a trap

Rule out our own fault first, with the validation layers and the steps in [debugging.md](./debugging.md). Put the workaround in BasicRHI, limited to
the driver that needs it, with the driver's version and a switch to test a later one. Add it here only if other code has to follow a rule.
