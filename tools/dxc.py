"""What the shader tools share: DXC, its flags as the render graph uses them, and the include folders of the source tree."""

import os
import re
import shutil
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
# The render graph adds these to every program (RenderGraph/ProgramBuild.cpp).
STAGE_DEFINES = {"cs": "COMPUTESHADER", "ps": "PSHADER", "vs": "VSHADER"}


def find_dxc(explicit):
    if explicit:
        return Path(explicit)
    sdk = os.environ.get("VULKAN_SDK")
    candidates = [Path(sdk) / "Bin/dxc.exe"] if sdk else []
    candidates += sorted(Path("C:/VulkanSDK").glob("*/Bin/dxc.exe"), reverse=True)
    for candidate in candidates:
        if candidate.is_file():
            return candidate
    raise RuntimeError("dxc.exe not found: pass --dxc or set VULKAN_SDK")


def find_shader_check(explicit):
    if explicit:
        return Path(explicit)
    path = ROOT / "build/shader-check/shader-check.exe"
    return path if path.is_file() else None


def spirv_flags():
    """The flags for SPIR-V with BasicRHI's Vulkan ABI (rhi_shader_abi.h)."""
    abi = (ROOT / "extern/BasicRHI/rhi_shader_abi.h").read_text()

    def constant(name):
        match = re.search(rf"\b{name}\s*=\s*(\d+)\s*;", abi)
        if not match:
            raise RuntimeError(f"Missing shader ABI constant: {name}")
        return match.group(1)

    flags = ["-spirv", "-fvk-use-dx-layout", "-fvk-use-dx-position-w", "-fspv-use-unknown-image-format", "-fspv-target-env=vulkan1.3",
             "-D", "BASICRHI_SHADER_API_VULKAN=1"]
    for option, name in [("resource", "RESOURCE"), ("sampler", "SAMPLER"), ("counter", "COUNTER")]:
        flags += [f"-fvk-bind-{option}-heap", constant(f"VULKAN_{name}_DESCRIPTOR_HEAP_BINDING"),
                  constant("VULKAN_DESCRIPTOR_HEAP_SET")]
    return flags


def stage_library_shaders(folder):
    """Copies the shader library to where the build stages it, ORGModuleServices/ in the shader folder. Returns the include folder."""
    staged = folder / "include"
    shutil.copytree(ROOT / "extern/ORGModuleServices/shaders", staged / "ORGModuleServices", dirs_exist_ok=True)
    return staged


def include_args(root, shader, library):
    """A shader's own Shaders folder, package/Shaders, then every feature's: the merged layout of Data/Shaders."""
    own = next((root / parent for parent in shader.parents if parent.name == "Shaders"), None)
    folders = [library, own, root / "package/Shaders", *sorted((root / "features").glob("*/Shaders"))]
    return [arg for folder in dict.fromkeys(filter(None, folders)) for arg in ("-I", str(folder))]


def push_bytes(dxc, dxil):
    """The size of a shader's ORG push block, from the DXIL reflection. 0 without one."""
    dump = subprocess.run([str(dxc), "-dumpbin", str(dxil)], capture_output=True, text=True).stdout
    match = re.search(r"\}\s*OrgBindings;\s*;\s*Offset:\s*\d+\s+Size:\s*(\d+)", dump)
    return int(match.group(1)) if match else 0
