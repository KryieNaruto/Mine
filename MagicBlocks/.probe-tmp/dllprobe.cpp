#include <windows.h>
#include <cstdio>
int main(int argc, char** argv) {
  HMODULE h = LoadLibraryA("vulkan-1.dll");
  char path[MAX_PATH] = {0};
  if (h) GetModuleFileNameA(h, path, MAX_PATH);
  std::printf("vulkan-1 => %s\n", path);
  // ???? exe ????????? vulkan-1
  HMODULE hv = GetModuleHandleA("vulkan-1.dll");
  std::printf("already loaded handle=%p\n", (void*)hv);
  return 0;
}
