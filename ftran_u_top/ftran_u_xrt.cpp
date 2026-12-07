#include "ftran_u.h"
#include "util/HFactor.h"

#include <stdexcept>

const bool ftran_u_eager_sync = true;

#ifdef FTRAN_U_XRT
#include <cstdlib>
#include <experimental/xrt_queue.h>
#include <utility>
#include <xrt/xrt_bo.h>
#include <xrt/xrt_device.h>
#include <xrt/xrt_kernel.h>

bool ftran_u_use_hw = std::getenv("FTRAN_U_XCLBIN") != nullptr;

template <typename T>
static void upload(xrt::bo& buffer, const T* data, size_t count) {
  if (!count) return;
  buffer.write(data, count * sizeof(T), 0);
  buffer.sync(XCL_BO_SYNC_BO_TO_DEVICE, count * sizeof(T), 0);
}

template <typename T>
static void download(xrt::bo& buffer, T* data, size_t count) {
  if (!count) return;
  buffer.sync(XCL_BO_SYNC_BO_FROM_DEVICE, count * sizeof(T), 0);
  buffer.read(data, count * sizeof(T), 0);
}

xrt::kernel ftran_kernel;
xrt::run ftran_run;
xrt::bo starts_bo, ends_bo, indices_bo, values_bo, pivot_indices_bo;
xrt::bo pivots_bo, rhs_bo, rhs_index_bo;
std::shared_future<void> pending_preload;
xrt::queue preload_queue;

static void ftran_u_shutdown() {
  // Destroy the queue before its worker can outlive the run or buffers.
  xrt::queue{std::move(preload_queue)};
  ftran_run = {};
  starts_bo = {};
  ends_bo = {};
  indices_bo = {};
  values_bo = {};
  pivot_indices_bo = {};
  pivots_bo = {};
  rhs_bo = {};
  rhs_index_bo = {};
  ftran_kernel = {};
}
#else
extern bool ftran_u_use_hw;
#endif

bool ftran_u_initialized = false;

void ftran_u_init() {
  if (ftran_u_initialized || !ftran_u_use_hw) return;
#ifdef FTRAN_U_XRT
  xrt::device device(0);
  xrt::kernel kernel(device, device.load_xclbin(std::getenv("FTRAN_U_XCLBIN")),
                     "ftran_u_hw", xrt::kernel::cu_access_mode::exclusive);
  const size_t int_bytes = FTRAN_U_BUFFER_SIZE * sizeof(int);
  const size_t double_bytes = FTRAN_U_BUFFER_SIZE * sizeof(double);
  xrt::bo starts(device, int_bytes, kernel.group_id(1));
  xrt::bo ends(device, int_bytes, kernel.group_id(2));
  xrt::bo indices(device, int_bytes, kernel.group_id(3));
  xrt::bo values(device, double_bytes, kernel.group_id(4));
  xrt::bo pivot_indices(device, int_bytes, kernel.group_id(5));
  xrt::bo pivots(device, FTRAN_U_BLOCK_SIZE * sizeof(double), kernel.group_id(8));
  xrt::bo rhs(device, double_bytes, kernel.group_id(11));
  xrt::bo rhs_index(device, int_bytes, kernel.group_id(12));
  // XRT's context manager must still be alive when the kernel is released.
  if (std::atexit(ftran_u_shutdown) != 0)
    throw std::runtime_error("Could not register FTRAN U shutdown");
  ftran_kernel = kernel;
  starts_bo = starts;
  ends_bo = ends;
  indices_bo = indices;
  values_bo = values;
  pivot_indices_bo = pivot_indices;
  pivots_bo = pivots;
  rhs_bo = rhs;
  rhs_index_bo = rhs_index;
#endif
  ftran_u_initialized = true;
}

int last_synced_id = 0;

static void check_factor_size(size_t column_count, size_t entry_count) {
  if (column_count > FTRAN_U_BUFFER_SIZE || entry_count > FTRAN_U_BUFFER_SIZE)
    throw std::length_error("FTRAN U exceeds FPGA buffer capacity");
}

static void load_factor(const int* u_start, const int* u_end, const int* u_index,
                        const double* u_value, const int* u_pivot_index,
                        int column_count, int entry_count, int factor_id) {
  last_synced_id = 0;
#ifdef FTRAN_U_XRT
  upload(starts_bo, u_start, column_count);
  upload(ends_bo, u_end, column_count);
  upload(indices_bo, u_index, entry_count);
  upload(values_bo, u_value, entry_count);
  upload(pivot_indices_bo, u_pivot_index, column_count);
  ftran_run = ftran_kernel(FTRAN_U_LOAD, starts_bo, ends_bo, indices_bo,
                           values_bo, pivot_indices_bo, column_count, entry_count,
                           pivots_bo, 0, 0, rhs_bo, rhs_index_bo, 0, 0);
  ftran_run.wait2();
#else
  check_factor_size(column_count, entry_count);
  ftran_u_hw(FTRAN_U_LOAD, u_start, u_end, u_index, u_value, u_pivot_index,
             column_count, entry_count, nullptr, 0, 0, nullptr, nullptr,
             0, 0, nullptr, nullptr);
#endif
  last_synced_id = factor_id;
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
       pivots = u_pivot_index, id = factor_id] {
        load_factor(starts.data(), ends.data(), indices.data(), values.data(),
                    pivots.data(), pivots.size(), indices.size(), id);
      });
#else
  load_factor(u_start.data(), u_last_p.data(), u_index.data(), u_value.data(),
              u_pivot_index.data(), u_pivot_index.size(), u_index.size(), factor_id);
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
                column_count, entry_count, factor_id);
    dirty = false;
  }

#ifdef FTRAN_U_XRT
  upload(rhs_bo, rhs_array, rhs_size);
  ftran_run.set_arg(0, FTRAN_U_COMPUTE);
  ftran_run.set_arg(13, rhs_size);
  int block_start = column_count;
  for (int i = 0; i < block_count; ++i) {
    block_start -= blocks[i];
    upload(pivots_bo, u_pivot_value + block_start, blocks[i]);
    ftran_run.set_arg(9, block_start);
    ftran_run.set_arg(10, blocks[i]);
    ftran_run.set_arg(14, rhs_count);
    ftran_run.start();
    ftran_run.wait2();
    rhs_count = ftran_kernel.read_register(ftran_kernel.offset(15));
    if (rhs_count < 0 || rhs_count > rhs_size) throw std::runtime_error("Invalid RHS count from ftran_u_hw");
    ticks += ftran_kernel.read_register(ftran_kernel.offset(16));
  }
  download(rhs_bo, rhs_array, rhs_size);
  download(rhs_index_bo, rhs_index, rhs_count);
#else
  int blockSum = 0;
  for (int blockI = 0; blockI < block_count; blockI++) {
    int block_start = column_count - blockSum - blocks[blockI];
    int block_ticks;
    ftran_u_hw(FTRAN_U_COMPUTE, nullptr, nullptr, nullptr, nullptr, nullptr, 0, 0, u_pivot_value + block_start, block_start, blocks[blockI], rhs_array, rhs_index, rhs_size, rhs_count, &rhs_count, &block_ticks);
    ticks += block_ticks;
    blockSum += blocks[blockI];
  }
#endif
}
