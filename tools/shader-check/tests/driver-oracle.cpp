// driver-oracle <device name part> <folder> <module.spv>...: compiles each compute module with the GPU's driver, writes the driver's ISA to
// <folder>/<module>.isa, runs the module over a fixed input buffer and prints a hash of its output. Two GPUs that print different hashes
// for a module without undefined behaviour disagree on its meaning. run_tests.py --driver compares an AMD card with a reference.
//
// Set 0: binding 0 is the input buffer, binding 1 the output buffer. 64 bytes of push constants.
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>
#include <vulkan/vulkan.h>
#define CHECK(x)                                             \
	do {                                                     \
		VkResult r_ = (x);                                   \
		if (r_ != VK_SUCCESS) {                              \
			std::fprintf(stderr, "%s failed: %d\n", #x, r_); \
			return 1;                                        \
		}                                                    \
	} while (0)
constexpr uint32_t kIn = 1 << 16, kOut = 1 << 16;
int main(int argc, char** argv)
{
	const char* want = argv[1];
	VkApplicationInfo app{ VK_STRUCTURE_TYPE_APPLICATION_INFO };
	app.apiVersion = VK_API_VERSION_1_3;
	VkInstanceCreateInfo ici{ VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
	ici.pApplicationInfo = &app;
	VkInstance instance;
	CHECK(vkCreateInstance(&ici, nullptr, &instance));
	uint32_t count = 0;
	vkEnumeratePhysicalDevices(instance, &count, nullptr);
	std::vector<VkPhysicalDevice> ds(count);
	vkEnumeratePhysicalDevices(instance, &count, ds.data());
	VkPhysicalDevice phys{};
	for (auto d : ds) {
		VkPhysicalDeviceProperties p;
		vkGetPhysicalDeviceProperties(d, &p);
		if (std::strstr(p.deviceName, want))
			phys = d;
	}
	if (!phys)
		return 1;
	VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR exec{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_EXECUTABLE_PROPERTIES_FEATURES_KHR };
	exec.pipelineExecutableInfo = 1;
	VkPhysicalDeviceVulkan13Features v13{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, &exec };
	VkPhysicalDeviceVulkan12Features v12{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &v13 };
	v12.runtimeDescriptorArray = 1;
	v12.shaderStorageBufferArrayNonUniformIndexing = 1;
	v12.scalarBlockLayout = 1;
	v13.shaderDemoteToHelperInvocation = 1;
	float pr = 1;
	VkDeviceQueueCreateInfo qci{ VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
	qci.queueCount = 1;
	qci.pQueuePriorities = &pr;
	const char* ext[] = { VK_KHR_PIPELINE_EXECUTABLE_PROPERTIES_EXTENSION_NAME };
	VkDeviceCreateInfo dci{ VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &v12 };
	dci.queueCreateInfoCount = 1;
	dci.pQueueCreateInfos = &qci;
	dci.enabledExtensionCount = 1;
	dci.ppEnabledExtensionNames = ext;
	VkDevice dev;
	CHECK(vkCreateDevice(phys, &dci, nullptr, &dev));
	VkQueue queue;
	vkGetDeviceQueue(dev, 0, 0, &queue);
	auto getReps = (PFN_vkGetPipelineExecutableInternalRepresentationsKHR)vkGetDeviceProcAddr(dev, "vkGetPipelineExecutableInternalRepresentationsKHR");
	VkPhysicalDeviceMemoryProperties mp;
	vkGetPhysicalDeviceMemoryProperties(phys, &mp);
	VkBuffer buf[2];
	uint32_t* map[2];
	VkDeviceSize sizes[2] = { kIn * 4, kOut * 4 };
	for (int i = 0; i < 2; ++i) {
		VkBufferCreateInfo b{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
		b.size = sizes[i];
		b.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
		CHECK(vkCreateBuffer(dev, &b, nullptr, &buf[i]));
		VkMemoryRequirements r;
		vkGetBufferMemoryRequirements(dev, buf[i], &r);
		uint32_t t = 0;
		for (; t < mp.memoryTypeCount; ++t)
			if ((r.memoryTypeBits >> t & 1) && (mp.memoryTypes[t].propertyFlags & 6) == 6)
				break;
		VkMemoryAllocateInfo a{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
		a.allocationSize = r.size;
		a.memoryTypeIndex = t;
		VkDeviceMemory m;
		CHECK(vkAllocateMemory(dev, &a, nullptr, &m));
		CHECK(vkBindBufferMemory(dev, buf[i], m, 0));
		CHECK(vkMapMemory(dev, m, 0, VK_WHOLE_SIZE, 0, (void**)&map[i]));
	}
	uint32_t s = 12345;
	for (uint32_t i = 0; i < kIn; ++i) {
		s = s * 1664525 + 1013904223;
		uint32_t v = s >> 24;
		map[0][i] = v < 40 ? 0 : v < 80 ? 0xFFFFFFFFu :
		                     v < 100    ? 1 :
		                                  v % 97;
	}
	VkDescriptorSetLayoutBinding lb[2]{ { 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT }, { 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT } };
	VkDescriptorSetLayoutCreateInfo lc{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
	lc.bindingCount = 2;
	lc.pBindings = lb;
	VkDescriptorSetLayout sl;
	CHECK(vkCreateDescriptorSetLayout(dev, &lc, nullptr, &sl));
	VkPushConstantRange pc{ VK_SHADER_STAGE_COMPUTE_BIT, 0, 64 };
	VkPipelineLayoutCreateInfo pl{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
	pl.setLayoutCount = 1;
	pl.pSetLayouts = &sl;
	pl.pushConstantRangeCount = 1;
	pl.pPushConstantRanges = &pc;
	VkPipelineLayout layout;
	CHECK(vkCreatePipelineLayout(dev, &pl, nullptr, &layout));
	VkDescriptorPoolSize ps{ VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2 };
	VkDescriptorPoolCreateInfo dpc{ VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
	dpc.maxSets = 1;
	dpc.poolSizeCount = 1;
	dpc.pPoolSizes = &ps;
	VkDescriptorPool dp;
	CHECK(vkCreateDescriptorPool(dev, &dpc, nullptr, &dp));
	VkDescriptorSetAllocateInfo da{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
	da.descriptorPool = dp;
	da.descriptorSetCount = 1;
	da.pSetLayouts = &sl;
	VkDescriptorSet set;
	CHECK(vkAllocateDescriptorSets(dev, &da, &set));
	for (uint32_t i = 0; i < 2; ++i) {
		VkDescriptorBufferInfo bi{ buf[i], 0, VK_WHOLE_SIZE };
		VkWriteDescriptorSet w{ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
		w.dstSet = set;
		w.dstBinding = i;
		w.descriptorCount = 1;
		w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		w.pBufferInfo = &bi;
		vkUpdateDescriptorSets(dev, 1, &w, 0, nullptr);
	}
	VkCommandPoolCreateInfo cp{ VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
	cp.flags = 2;
	VkCommandPool pool;
	CHECK(vkCreateCommandPool(dev, &cp, nullptr, &pool));
	VkCommandBufferAllocateInfo ca{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
	ca.commandPool = pool;
	ca.commandBufferCount = 1;
	VkCommandBuffer cb;
	CHECK(vkAllocateCommandBuffers(dev, &ca, &cb));
	for (int f = 3; f < argc; ++f) {
		std::ifstream file(argv[f], std::ios::binary);
		std::vector<char> code((std::istreambuf_iterator<char>(file)), {});
		auto name = std::filesystem::path(argv[f]).stem().string();
		VkShaderModuleCreateInfo sm{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
		sm.codeSize = code.size();
		sm.pCode = (uint32_t*)code.data();
		VkShaderModule mod;
		CHECK(vkCreateShaderModule(dev, &sm, nullptr, &mod));
		VkComputePipelineCreateInfo pi{ VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
		pi.flags = VK_PIPELINE_CREATE_CAPTURE_INTERNAL_REPRESENTATIONS_BIT_KHR;
		pi.layout = layout;
		pi.stage = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, mod, "main" };
		VkPipeline p;
		CHECK(vkCreateComputePipelines(dev, 0, 1, &pi, nullptr, &p));
		VkPipelineExecutableInfoKHR info{ VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_INFO_KHR };
		info.pipeline = p;
		uint32_t n = 0;
		getReps(dev, &info, &n, nullptr);
		std::vector<VkPipelineExecutableInternalRepresentationKHR> r(n, { VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_INTERNAL_REPRESENTATION_KHR });
		getReps(dev, &info, &n, r.data());
		std::vector<std::vector<char>> d(n);
		for (uint32_t i = 0; i < n; ++i) {
			d[i].resize(r[i].dataSize);
			r[i].pData = d[i].data();
		}
		getReps(dev, &info, &n, r.data());
		std::ofstream isa(std::string(argv[2]) + "/" + name + ".isa");
		for (uint32_t i = 0; i < n; ++i)
			if (r[i].isText && std::strstr(r[i].name, "ISA")) {
				std::string t(d[i].data());
				isa << t.substr(0, t.find("\ts_code_end"));
			}
		// A module with a loop is never executed: a miscompiled exit makes it endless, which hangs the GPU for everyone. Its ISA is written above.
		bool loops = false;
		const uint32_t* w = (const uint32_t*)code.data();
		for (size_t i = 5; i < code.size() / 4 && (w[i] >> 16); i += w[i] >> 16) loops |= (w[i] & 0xFFFF) == 246;
		if (loops) {
			std::printf("%s compiled-only written=0\n", name.c_str());
			continue;
		}
		for (uint32_t i = 0; i < kOut; ++i) map[1][i] = 0xCDCDCDCDu;
		VkCommandBufferBeginInfo bb{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
		vkBeginCommandBuffer(cb, &bb);
		vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p);
		vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, nullptr);
		uint32_t push[16] = { 0, 1, 64, 0xFFFFFFFFu, 5, 50, 7, 8 };
		vkCmdPushConstants(cb, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 64, push);
		vkCmdDispatch(cb, 64, 1, 1);
		VkMemoryBarrier mb{ VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT };
		vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
		vkEndCommandBuffer(cb);
		VkSubmitInfo si{ VK_STRUCTURE_TYPE_SUBMIT_INFO };
		si.commandBufferCount = 1;
		si.pCommandBuffers = &cb;
		CHECK(vkQueueSubmit(queue, 1, &si, 0));
		CHECK(vkQueueWaitIdle(queue));
		uint64_t h = 1469598103934665603ull;
		uint32_t written = 0;
		for (uint32_t i = 0; i < kOut; ++i) {
			h = (h ^ map[1][i]) * 1099511628211ull;
			written += map[1][i] != 0xCDCDCDCDu;
		}
		std::printf("%s %016llx written=%u\n", name.c_str(), (unsigned long long)h, written);
	}
}
