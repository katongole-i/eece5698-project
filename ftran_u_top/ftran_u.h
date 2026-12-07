#ifndef FTRANU_H
#define FTRANU_H

#define FTRAN_U_BUFFER_SIZE 16360
// Reserve the tail of the factor BO for up to one block length per column.
#define FTRAN_U_BLOCK_LENGTH_WORDS (FTRAN_U_BUFFER_SIZE / 8)
#define FTRAN_U_FACTOR_WORDS (FTRAN_U_BUFFER_SIZE + FTRAN_U_BLOCK_LENGTH_WORDS)
#define FTRAN_U_RHS_WORDS (FTRAN_U_BUFFER_SIZE / 4)
#define FTRAN_U_LOAD 0
#define FTRAN_U_COMPUTE 1

// A 256-bit transfer word holds eight ints or four doubles.
struct FtranUWord {
  int lane[8];
};

extern "C" void ftran_u_hw(int mode, const FtranUWord* factor, int column_count,
                           int entry_count, FtranUWord* rhs_array, int rhs_size,
                           int blocks_to_load, int* synthetic_ticks);

void ftran_u_init();
bool ftran_u_needs_blocks(int factor_id, bool dirty);

void ftran_u_xrt(const int* u_start, const int* u_end, const int* u_index, const double* u_value, const int* u_pivot_index, int column_count, int entry_count, const double* u_pivot_value, const int* blocks, int block_count, double* rhs_array, int* rhs_index, int rhs_size, int& rhs_count, double& ticks, int factor_id, bool& dirty);

#endif//FTRANU_H
