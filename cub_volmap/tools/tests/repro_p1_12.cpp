#include "monitor/DiskIoMonitor.hpp"
#include <cstdio>
#include <fcntl.h>
#include <sys/resource.h>
#include <unistd.h>
#include <vector>
using namespace cub_volmap;
int main() {
  DiskIoMonitor dm;
  dm.begin("/data", 0);
  std::printf("P1-12 after begin: isAvailable=%d busy=%d\n", dm.state() == 1 ? 1 : 0, dm.isBusy() ? 1 : 0);
  if (!dm.state() == 1) return 0;
  // Trigger transient EMFILE by lowering RLIMIT_NOFILE to current open fd count
  struct rlimit orig{}, low{};
  getrlimit(RLIMIT_NOFILE, &orig);
  std::vector<int> fds;
  low.rlim_cur = 32; low.rlim_max = orig.rlim_max;
  setrlimit(RLIMIT_NOFILE, &low);
  for (int i = 0; i < 40; i++) {
    int fd = open("/dev/null", O_RDONLY);
    if (fd < 0) break;
    fds.push_back(fd);
  }
  dm.sample(0); // fopen("/proc/diskstats") fails with EMFILE -> sets state_ = -1!
  bool availAfterFail = dm.state() == 1;
  for (int fd : fds) close(fd);
  setrlimit(RLIMIT_NOFILE, &orig);
  // Now FDs are free again, try sampling again -> permanently dead!
  usleep(60000);
  dm.sample(0);
  std::printf("P1-12 after transient EMFILE & recovery: availAfterFail=%d availAfterRecovery=%d\n",
              availAfterFail ? 1 : 0, dm.state() == 1 ? 1 : 0);
  return 0;
}
