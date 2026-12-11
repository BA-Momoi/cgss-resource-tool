#pragma once
#include <iostream>
#include <vulkan/vulkan.h>
#include <GLFW/glfw3.h>
#include <glm/glm.hpp>

#ifdef __cplusplus
extern "C" {
#endif
	
	class Mode_View {
	private:
		Mode_View();
		~Mode_View();
		void init_Window(int ,int);
		void create_Instance();
		void setupDebugMessenger();
		void createSurface();
		void pickPhysicalDevice();
		void createLogicalDevice();
		void createSwapChain();
		void createcommandPool();
	public:
		static int width;
		static int height;
		static bool framebufferResized;
		static GLFWwindow* window;
		static VkInstance instance;
		static VkDebugUtilsMessengerEXT debugMessenger;
		static VkPhysicalDevice physicalDevice ;
		static VkDevice device;
		static VkQueue graphicsQueue;
		static VkSurfaceKHR surface;

	};
#ifdef __cplusplus
}
#endif