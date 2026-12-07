#include "ftran_u.h"
#include "util/HFactor.h"

#include <math.h>
#include <string.h>
#include <stdexcept>

const bool ftran_u_eager_sync = false;

#ifdef FTRAN_U_XRT
#include <cstdlib>
#include <experimental/xrt_queue.h>
#include <utility>
#include <xrt/xrt_bo.h>
#include <xrt/xrt_device.h>
#include <xrt/xrt_kernel.h>

bool ftran_u_use_hw = std::getenv("FTRAN_U_XCLBIN") != nullptr;

xrt::kernel ftran_kernel;
xrt::run ftran_run;
xrt::bo factor_bo, rhs_bo;
FtranUWord* factor_words;
FtranUWord* rhs_words;
std::shared_future<void> pending_preload;
xrt::queue preload_queue;

static void ftran_u_shutdown() {
  // Destroy the queue before its worker can outlive the run or buffers.
  xrt::queue{std::move(preload_queue)};
  ftran_run = {};
  factor_bo = {};
  rhs_bo = {};
  ftran_kernel = {};
}
#else
extern bool ftran_u_use_hw;
FtranUWord factor_words[FTRAN_U_FACTOR_WORDS];
FtranUWord rhs_words[FTRAN_U_RHS_WORDS];
#endif

bool ftran_u_initialized = false;

void ftran_u_init() {
  if (ftran_u_initialized || !ftran_u_use_hw) return;
#ifdef FTRAN_U_XRT
  xrt::device device(0);
  xrt::kernel kernel(device, device.load_xclbin(std::getenv("FTRAN_U_XCLBIN")),
                     "ftran_u_hw", xrt::kernel::cu_access_mode::exclusive);
  xrt::bo factor(device, FTRAN_U_FACTOR_WORDS * sizeof(FtranUWord), kernel.group_id(1));
  xrt::bo rhs(device, FTRAN_U_RHS_WORDS * sizeof(FtranUWord), kernel.group_id(4));
  // XRT's context manager must still be alive when the kernel is released.
  if (std::atexit(ftran_u_shutdown) != 0)
    throw std::runtime_error("Could not register FTRAN U shutdown");
  ftran_kernel = kernel;
  factor_bo = factor;
  factor_words = factor_bo.map<FtranUWord*>();
  rhs_bo = rhs;
  rhs_words = rhs_bo.map<FtranUWord*>();
#endif
  ftran_u_initialized = true;
}

int last_synced_id = 0;
bool blocks_synced = false;

bool ftran_u_needs_blocks(int factor_id, bool dirty) {
#ifdef FTRAN_U_XRT
  // A queued factor load invalidates the block lengths.
  if (pending_preload.valid()) return true;
#endif
  return dirty || last_synced_id != factor_id || !blocks_synced;
}

static void check_factor_size(size_t column_count, size_t entry_count) {
  if (column_count > FTRAN_U_BUFFER_SIZE || entry_count > FTRAN_U_BUFFER_SIZE)
    throw std::length_error("FTRAN U exceeds FPGA buffer capacity");
}

static size_t pack(FtranUWord* dest, const void* data, size_t bytes) {
  if (!bytes) return 0;
  size_t words = (bytes + sizeof(*dest) - 1) / sizeof(*dest);
  if (bytes % sizeof(*dest)) memset(dest + words - 1, 0, sizeof(*dest));
  memcpy(dest, data, bytes);
  return words;
}

static void load_factor(const int* u_start, const int* u_end, const int* u_index,
                        const double* u_value, const int* u_pivot_index,
                        const double* u_pivot_value, int column_count,
                        int entry_count, int factor_id) {
  check_factor_size(column_count, entry_count);
  last_synced_id = 0;
  size_t pos = pack(factor_words, u_start, column_count * sizeof(int));
  pos += pack(factor_words + pos, u_end, column_count * sizeof(int));
  pos += pack(factor_words + pos, u_index, entry_count * sizeof(int));
  pos += pack(factor_words + pos, u_value, entry_count * sizeof(double));
  pos += pack(factor_words + pos, u_pivot_index, column_count * sizeof(int));
  pos += pack(factor_words + pos, u_pivot_value, column_count * sizeof(double));
#ifdef FTRAN_U_XRT
  if (pos) factor_bo.sync(XCL_BO_SYNC_BO_TO_DEVICE, pos * sizeof(*factor_words), 0);
  ftran_run = ftran_kernel(FTRAN_U_LOAD, factor_bo, column_count, entry_count,
                           rhs_bo, 0, 0);
  ftran_run.wait2();
#else
  int unused_ticks = 0;
  ftran_u_hw(FTRAN_U_LOAD, factor_words, column_count, entry_count, rhs_words, 0, 0, &unused_ticks);
#endif
  last_synced_id = factor_id;
  blocks_synced = false;
}

void HFactor::ftranUChanged() {
  if (!ftran_u_eager_sync || !ftran_u_use_hw) {
    ftran_u_dirty = true;
    return;
  }
#ifdef FTRAN_U_XRT
  ftran_u_init();
  pending_preload = preload_queue.enqueue(
      [starts = u_start, ends = u_last_p, indices = u_index, values = u_value,
       pivots = u_pivot_index, pivot_values = u_pivot_value, id = factor_id] {
        load_factor(starts.data(), ends.data(), indices.data(), values.data(),
                    pivots.data(), pivot_values.data(), pivots.size(), indices.size(), id);
      });
#else
  load_factor(u_start.data(), u_last_p.data(), u_index.data(), u_value.data(),
              u_pivot_index.data(), u_pivot_value.data(), u_pivot_index.size(),
              u_index.size(), factor_id);
#endif
  ftran_u_dirty = false;
}

void ftran_u_xrt(const int* u_start, const int* u_end, const int* u_index, const double* u_value, const int* u_pivot_index, int column_count, int entry_count, const double* u_pivot_value, const int* blocks, int block_count, double* rhs_array, int* rhs_index, int rhs_size, int& rhs_count, double& ticks, int factor_id, bool& dirty) {
  if (!rhs_size) return;
  if (column_count < rhs_size) throw std::invalid_argument("Incomplete U factor for FPGA FTRAN");
  check_factor_size(column_count, entry_count);
#ifdef FTRAN_U_XRT
  ftran_u_init();
  if (ftran_u_eager_sync && pending_preload.valid()) {
    auto preload = pending_preload;
    pending_preload = {};
    preload.get();
  }
#endif

  // Another HFactor can displace this factor from the shared kernel.
  if (dirty || last_synced_id != factor_id) {
    load_factor(u_start, u_end, u_index, u_value, u_pivot_index,
                u_pivot_value, column_count, entry_count, factor_id);
    dirty = false;
  }

  int blocks_to_load = blocks_synced ? 0 : block_count;
  if (blocks_to_load) {
    size_t words = pack(factor_words + FTRAN_U_BUFFER_SIZE, blocks, block_count * sizeof(int));
#ifdef FTRAN_U_XRT
    factor_bo.sync(XCL_BO_SYNC_BO_TO_DEVICE, words * sizeof(FtranUWord),
                   FTRAN_U_BUFFER_SIZE * sizeof(FtranUWord));
#endif
  }

  size_t rhs_bytes = rhs_size * sizeof(double);
  size_t words = pack(rhs_words, rhs_array, rhs_bytes);
#ifdef FTRAN_U_XRT
  rhs_bo.sync(XCL_BO_SYNC_BO_TO_DEVICE, words * sizeof(*rhs_words), 0);
  ftran_run.set_arg(0, FTRAN_U_COMPUTE);
  ftran_run.set_arg(5, rhs_size);
  ftran_run.set_arg(6, blocks_to_load);
  ftran_run.start();
  ftran_run.wait2();
  ticks += ftran_kernel.read_register(ftran_kernel.offset(7));
  rhs_bo.sync(XCL_BO_SYNC_BO_FROM_DEVICE, rhs_bytes, 0);
#else
  int synthetic_ticks;
  ftran_u_hw(FTRAN_U_COMPUTE, factor_words, column_count, entry_count, rhs_words,
             rhs_size, blocks_to_load, &synthetic_ticks);
  ticks += synthetic_ticks;
#endif
  blocks_synced = true;
  memcpy(rhs_array, rhs_words, rhs_bytes);
  rhs_count = 0;
  for (int i = 0; i < rhs_size; ++i) {
    if (fabs(rhs_array[i]) > kHighsTiny)
      rhs_index[rhs_count++] = i;
    else
      rhs_array[i] = 0;
  }
}
