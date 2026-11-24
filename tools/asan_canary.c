/* ASan canary(2026-11-24):故意 use-after-free——./build.sh asan 构建期自检消费。
 * 期望:运行输出含 "ERROR: AddressSanitizer"(检测力阳性证明,防未插桩假绿——
 * "阳性测试才揪得出豁免过松"教训);canary 未报出 = 工具链未生效,构建红灯。
 * 仅 asan 档编译运行(产物落 build/tmp),不入常规产物/门禁。 */
#include <stdlib.h>
#include <stdio.h>

int main(void) {
  volatile char* p = (char*)malloc(8);   /* volatile:防优化消掉触雷访存 */
  if (!p) return 2;
  free((void*)p);
  p[0] = 1;                              /* 期望报点:heap-use-after-free */
  printf("no report: %d\n", (int)p[0]);
  return 0;
}
