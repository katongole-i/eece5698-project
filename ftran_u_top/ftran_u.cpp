#include "ftran_u.h"

#include <cmath>
#include <string.h>

int start_buffer[FTRAN_U_BUFFER_SIZE];
int end_buffer[FTRAN_U_BUFFER_SIZE];
int index_buffer[FTRAN_U_BUFFER_SIZE];
double value_buffer[FTRAN_U_BUFFER_SIZE];
int pivot_index_buffer[FTRAN_U_BUFFER_SIZE];
double pivot_value_buffer[FTRAN_U_BUFFER_SIZE];
int block_length_buffer[FTRAN_U_BUFFER_SIZE];
double rhs_buffer[FTRAN_U_BUFFER_SIZE];

static int load_ints(const FtranUWord* factor, int count, int* dest) {
#pragma HLS INLINE
  int words = (count + 7) / 8;
  for (int i = 0; i < words; ++i) {
    FtranUWord word = factor[i];
    for (int j = 0; j < 8; ++j) dest[8 * i + j] = word.lane[j];
  }
  return words;
}

static int load_doubles(const FtranUWord* factor, int count, double* dest) {
#pragma HLS INLINE
  int words = (count + 3) / 4;
  for (int i = 0; i < words; ++i) {
    FtranUWord word = factor[i];
    double lane[4];
    memcpy(lane, &word, sizeof(word));
    for (int j = 0; j < 4; ++j) dest[4 * i + j] = lane[j];
  }
  return words;
}

void ftran_u_hw(int mode, const FtranUWord* factor, int column_count,
                int entry_count, FtranUWord* rhs_array, int rhs_size,
                int blocks_to_load, int* synthetic_ticks) {
#pragma HLS INTERFACE mode=m_axi port=factor offset=slave bundle=factor_data depth=FTRAN_U_FACTOR_WORDS
#pragma HLS INTERFACE mode=m_axi port=rhs_array offset=slave bundle=work depth=FTRAN_U_RHS_WORDS
#pragma HLS INTERFACE mode=s_axilite port=mode bundle=control
#pragma HLS INTERFACE mode=s_axilite port=factor bundle=control
#pragma HLS INTERFACE mode=s_axilite port=column_count bundle=control
#pragma HLS INTERFACE mode=s_axilite port=entry_count bundle=control
#pragma HLS INTERFACE mode=s_axilite port=rhs_array bundle=control
#pragma HLS INTERFACE mode=s_axilite port=rhs_size bundle=control
#pragma HLS INTERFACE mode=s_axilite port=blocks_to_load bundle=control
#pragma HLS INTERFACE mode=s_axilite port=synthetic_ticks bundle=control
#pragma HLS INTERFACE mode=s_axilite port=return bundle=control

#pragma HLS BIND_STORAGE variable=start_buffer type=ram_2p impl=bram
#pragma HLS ARRAY_RESHAPE variable=start_buffer cyclic factor=32 dim=1
#pragma HLS BIND_STORAGE variable=end_buffer type=ram_2p impl=bram
#pragma HLS ARRAY_RESHAPE variable=end_buffer cyclic factor=32 dim=1
#pragma HLS BIND_STORAGE variable=index_buffer type=ram_2p impl=bram
#pragma HLS ARRAY_RESHAPE variable=index_buffer cyclic factor=32 dim=1
#pragma HLS BIND_STORAGE variable=value_buffer type=ram_2p impl=bram
#pragma HLS ARRAY_RESHAPE variable=value_buffer cyclic factor=32 dim=1
#pragma HLS BIND_STORAGE variable=pivot_index_buffer type=ram_2p impl=bram
#pragma HLS ARRAY_RESHAPE variable=pivot_index_buffer cyclic factor=32 dim=1
#pragma HLS BIND_STORAGE variable=pivot_value_buffer type=ram_2p impl=bram
#pragma HLS ARRAY_RESHAPE variable=pivot_value_buffer cyclic factor=32 dim=1
#pragma HLS BIND_STORAGE variable=block_length_buffer type=ram_1p impl=bram
#pragma HLS ARRAY_RESHAPE variable=block_length_buffer cyclic factor=8 dim=1
#pragma HLS BIND_STORAGE variable=rhs_buffer type=ram_2p impl=bram
#pragma HLS ARRAY_RESHAPE variable=rhs_buffer cyclic factor=4 dim=1

  if (mode == FTRAN_U_LOAD) {
    int pos = load_ints(factor, column_count, start_buffer);
    pos += load_ints(factor + pos, column_count, end_buffer);
    pos += load_ints(factor + pos, entry_count, index_buffer);
    pos += load_doubles(factor + pos, entry_count, value_buffer);
    pos += load_ints(factor + pos, column_count, pivot_index_buffer);
    load_doubles(factor + pos, column_count, pivot_value_buffer);
    *synthetic_ticks = 0;
    return;
  }

  load_ints(factor + FTRAN_U_BUFFER_SIZE, blocks_to_load, block_length_buffer);
  int rhs_words = load_doubles(rhs_array, rhs_size, rhs_buffer);
  int ticks = 0;
  int block_start = column_count;
  for (int block = 0; block_start > 0; ++block) {
#pragma HLS PIPELINE off
    int block_size = block_length_buffer[block];
    block_start -= block_size;
    for (int j = block_size - 1; j >= 0; --j) {
      #pragma HLS UNROLL factor=8
      int i_logic = block_start + j;
      int pivot_row = pivot_index_buffer[i_logic];
      if (pivot_row == -1) continue;

      double multiplier = rhs_buffer[pivot_row];
      if (std::fabs(multiplier) > 1e-14) {
        int start = start_buffer[i_logic];
        int end = end_buffer[i_logic];

        double pivot = pivot_value_buffer[i_logic];
        if (pivot != 1.0) {
          if (pivot == -1.0) multiplier = -multiplier;
          else multiplier /= pivot;
          #pragma HLS DEPENDENCE variable=rhs_buffer type=inter dependent=false
          rhs_buffer[pivot_row] = multiplier;
        }
        if (i_logic >= rhs_size) ticks += end - start;
        if (start < end) {
          for (int k = start; k < end; ++k) {
            #pragma HLS PIPELINE II=1
            #pragma HLS DEPENDENCE variable=rhs_buffer type=inter dependent=false
            rhs_buffer[index_buffer[k]] -= multiplier * value_buffer[k];
          }
        }
      } else {
        rhs_buffer[pivot_row] = 0;
      }
    }
  }

  for (int i = 0; i < rhs_words; ++i) {
    FtranUWord word;
    double lane[4];
    for (int j = 0; j < 4; ++j) lane[j] = rhs_buffer[4 * i + j];
    memcpy(&word, lane, sizeof(word));
    rhs_array[i] = word;
  }
  *synthetic_ticks = ticks;
}
