/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <stdio.h>
#include <stdbool.h>
#include <stdint.h>
#include <inttypes.h>
#include <unistd.h>
#include <complex.h>
#include <math.h>
#ifdef DEBUG
#include <pthread.h>                // pthread_mutex_*
#endif
#include <string.h>                 // memcpy, memmove
#include <sys/time.h>               // struct timeval
#include <liquid/liquid.h>
#include "config.h"                 // *_DEBUG
#ifndef HAVE_PTHREAD_BARRIERS
#include "pthread_barrier.h"
#endif
#include "block.h"                  // struct block, block_connection_is_shutdown_signaled
#include "dumpfile.h"               // dumpfile_*
#include "util.h"                   // NEW, XCALLOC, octet_string_new
#include "fastddc.h"                // fft_channelizer_create, fastddc_inv_cc
#include "libfec/fec.h"             // viterbi27
#include "hfdl.h"                   // HFDL_SYMBOL_RATE, SPS
#include "metadata.h"               // struct metadata
#include "pdu.h"                    // pdu_decoder_queue_push, hfdl_pdu_metadata_create
#include "statsd.h"                 // statsd_*
#include "globals.h"                // Config

#define PREKEY_LEN 448
#define A_LEN 127
#define M1_LEN 127
#define M2_LEN 15
#define M_SHIFT_CNT 8
#define T_LEN 15
#define DATA_FRAME_LEN 30
#define DATA_FRAME_CNT_SINGLE_SLOT 72
#define DATA_FRAME_CNT_DOUBLE_SLOT 168
#define DATA_SYMBOLS_CNT_MAX (DATA_FRAME_CNT_DOUBLE_SLOT * DATA_FRAME_LEN)
#define PREAMBLE_LEN (2 * A_LEN + M1_LEN + M2_LEN + 9 * T_LEN)
// LMS equaliser input samples (2 per symbol) from M1 to the end of a double slot frame, with margin
#define LS_X_MAX (2 * (M1_LEN + M2_LEN + 9 * T_LEN + DATA_FRAME_CNT_DOUBLE_SLOT * (DATA_FRAME_LEN + T_LEN)) + 64)
#define SINGLE_SLOT_FRAME_LEN (PREKEY_LEN + PREAMBLE_LEN + DATA_FRAME_CNT_SINGLE_SLOT * (DATA_FRAME_LEN + T_LEN))

#define CORR_THRESHOLD_A1 0.36f
#define CORR_THRESHOLD_A2 0.3f
#define MAX_SEARCH_RETRIES 3
#define COSTAS_RESET_DPHI 0.25f

// Demodulator settings. A channel's main demodulator uses Demod_main. A burst
// it fails to decode is run again, from the buffered samples, by a retry
// demodulator for each of Demod_retry until one decodes it.
struct demod_params {
	float corr_threshold_m1;
	int32_t eq_len;             // LMS equaliser taps (half-symbol spaced)
	float eq_bw;                // LMS equaliser adaptation rate
	float costas_alpha;         // phase loop proportional gain
	float costas_beta_k;        // phase loop integral gain = beta_k * alpha^2
	float symsync_bw;           // symbol timing loop bandwidth
	float agc_bw;
	float costas_search_leak;   // while searching, pull the loop frequency towards 0 by this fraction per symbol
	bool ls_eq;                 // re-equalise the data after the burst with least-squares taps (ls_taps)
	bool distance_soft_bits;    // soft bits from constellation distances instead of liquid-dsp's
};

static struct demod_params const Demod_main = {
	.corr_threshold_m1 = 0.2f, .eq_len = 11, .eq_bw = 0.1f, .costas_alpha = 0.1f,
	.costas_beta_k = 0.03f, .symsync_bw = 0.001f, .agc_bw = 0.003f,
	.costas_search_leak = 0.001f, .ls_eq = true, .distance_soft_bits = true,
};

static struct demod_params const Demod_retry[] = {
	{       // upstream dumphfdl's settings
		.corr_threshold_m1 = 0.3f, .eq_len = 15, .eq_bw = 0.1f, .costas_alpha = 0.1f,
		.costas_beta_k = 0.047f, .symsync_bw = 0.001f, .agc_bw = 0.01f,
	},
	{
		.corr_threshold_m1 = 0.3f, .eq_len = 9, .eq_bw = 0.1f, .costas_alpha = 0.1f,
		.costas_beta_k = 0.03f, .symsync_bw = 0.001f, .agc_bw = 0.003f,
	},
	{
		.corr_threshold_m1 = 0.3f, .eq_len = 15, .eq_bw = 0.1f, .costas_alpha = 0.2f,
		.costas_beta_k = 0.047f, .symsync_bw = 0.001f, .agc_bw = 0.01f,
	},
	{
		.corr_threshold_m1 = 0.3f, .eq_len = 13, .eq_bw = 0.1f, .costas_alpha = 0.07f,
		.costas_beta_k = 0.02f, .symsync_bw = 0.001f, .agc_bw = 0.003f,
	},
};
#define RETRY_MAX (int32_t)(sizeof(Demod_retry) / sizeof(Demod_retry[0]))

#define HFDL_SSB_CARRIER_OFFSET_HZ 1440

typedef enum {
	SAMPLER_EMIT_BITS = 1,
	SAMPLER_EMIT_SYMBOLS = 2,
	SAMPLER_SKIP = 3
} sampler_state;

typedef enum {
	FRAMER_A1_SEARCH = 1,
	FRAMER_A2_SEARCH = 2,
	FRAMER_M1_SEARCH = 3,
	FRAMER_M2_SKIP = 4,
	FRAMER_EQ_TRAIN = 5,
	FRAMER_DATA_1 = 6,      // first half of data frame
	FRAMER_DATA_2 = 7       // second half
} framer_state;

// values correspond to numbers of bits per symbol (arity)
typedef enum {
	M_UNKNOWN = 0,
	M_BPSK = 1,
	M_PSK4 = 2,
	M_PSK8 = 3
} mod_arity;
#define MOD_ARITY_MAX M_PSK8
#define MODULATION_CNT 4

struct hfdl_params {
	mod_arity scheme;
	int32_t data_segment_cnt;
	int32_t code_rate;
	int32_t deinterleaver_push_column_shift;
};

static struct hfdl_params const hfdl_frame_params[M_SHIFT_CNT] = {
	// 300 bps, single slot
	[0] = {
		.scheme = M_BPSK,
		.data_segment_cnt = DATA_FRAME_CNT_SINGLE_SLOT,
		.code_rate = 4,
		.deinterleaver_push_column_shift = 17
	},
	// 600 bps, single slot
	[1] = {
		.scheme = M_BPSK,
		.data_segment_cnt = DATA_FRAME_CNT_SINGLE_SLOT,
		.code_rate = 2,
		.deinterleaver_push_column_shift = 17
	},
	// 1200 bps, single slot
	[2] = {
		.scheme = M_PSK4,
		.data_segment_cnt = DATA_FRAME_CNT_SINGLE_SLOT,
		.code_rate = 2,
		.deinterleaver_push_column_shift = 17
	},
	// 1800 bps, single slot
	[3] = {
		.scheme = M_PSK8,
		.data_segment_cnt = DATA_FRAME_CNT_SINGLE_SLOT,
		.code_rate = 2,
		.deinterleaver_push_column_shift = 17
	},
	// 300 bps, double slot
	[4] = {
		.scheme = M_BPSK,
		.data_segment_cnt = DATA_FRAME_CNT_DOUBLE_SLOT,
		.code_rate = 4,
		.deinterleaver_push_column_shift = 23
	},
	// 600 bps, double slot
	[5] = {
		.scheme = M_BPSK,
		.data_segment_cnt = DATA_FRAME_CNT_DOUBLE_SLOT,
		.code_rate = 2,
		.deinterleaver_push_column_shift = 23
	},
	// 1200 bps, double slot
	[6] = {
		.scheme = M_PSK4,
		.data_segment_cnt = DATA_FRAME_CNT_DOUBLE_SLOT,
		.code_rate = 2,
		.deinterleaver_push_column_shift = 23
	},
	// 1800 bps, double slot
	[7] = {
		.scheme = M_PSK8,
		.data_segment_cnt = DATA_FRAME_CNT_DOUBLE_SLOT,
		.code_rate = 2,
		.deinterleaver_push_column_shift = 23
	}
};

struct nf_stats_thread_ctx {
	struct block **channel_block_list;
	int32_t channel_cnt;
};

#define SYMSYNC_PFB_CNT 16          // number of filter in symsync polyphase filterbank
#define HFDL_MF_SYMBOL_DELAY 3      // delay introduced by matched filter (measured in symbols)
#define HFDL_MF_TAPS_CNT 19         // SPS * 3 symbols of delay * 2 + 1
static float hfdl_matched_filter[HFDL_MF_TAPS_CNT] = {
	-0.0170974647427123, 0.01148231492068473, 0.03138375667422348, 0.009454398851680437,
	-0.04161644170893816, -0.06451564801420356, -0.005495792933327306, 0.1316404671361545,
	0.2759693160697777, 0.3375901874933208, 0.2759693160697777, 0.1316404671361545,
	-0.005495792933327306, -0.06451564801420356, -0.04161644170893816, 0.009454398851680437,
	0.03138375667422348, 0.01148231492068473, -0.0170974647427123
};
static float hfdl_matched_filter_interp[HFDL_MF_TAPS_CNT];

static float complex T_seq[2][T_LEN] = {
	[0] = { 1.f, 1.f, 1.f, -1.f, 1.f, 1.f, -1.f, -1.f, 1.f, -1.f, 1.f, -1.f, -1.f, -1.f, -1.f },
	[1] = { -1.f, -1.f, -1.f, 1.f, -1.f, -1.f, 1.f, 1.f, -1.f, 1.f, -1.f, 1.f, 1.f, 1.f, 1.f }
};

#ifdef DEBUG
static struct {
	int32_t A1_found, A2_found, M1_found;
	int32_t train_bits_total, train_bits_bad;
	float A1_corr_total, A2_corr_total, M1_corr_total;
} S;

static pthread_mutex_t S_lock = PTHREAD_MUTEX_INITIALIZER;

#define STATS_UPDATE(what) \
do { \
	pthread_mutex_lock(&S_lock); \
	what; \
	pthread_mutex_unlock(&S_lock); \
} while(0);
#else
#define STATS_UPDATE(what) nop()
#endif // DEBUG

static uint32_t T = 0x9AF;      // training sequence

static bsequence A_bs, M1[M_SHIFT_CNT], M2[M_SHIFT_CNT];

// constellation points of each data modulation, indexed by symbol value, in the
// bit order liquid-dsp's modems use (filled in by hfdl_init_globals)
static float complex Constellation[MOD_ARITY_MAX + 1][1 << MOD_ARITY_MAX];

/**********************************
 * Forward declarations
 **********************************/

typedef struct costas *costas;
typedef struct deinterleaver *deinterleaver;
typedef struct descrambler *descrambler;
struct hfdl_channel;

static void *hfdl_decoder_thread(void *ctx);
static int32_t match_sequence(bsequence *templates, size_t template_cnt, bsequence bits, float *result_corr);
static void compute_train_bit_error_cnt(struct hfdl_channel *c);
static void decode_user_data(struct hfdl_channel *c);
static void dispatch_pdu(struct hfdl_channel *c, uint8_t *buf, size_t len);
static void sampler_reset(struct hfdl_channel *c);
static void framer_reset(struct hfdl_channel *c);
static void *noise_floor_stats_thread(void *ctx);
static void demod_init(struct hfdl_channel *c);
static void demod_destroy(struct hfdl_channel *c);
static void finish_frame(struct hfdl_channel *c, uint8_t *buf, size_t len);
static void schedule_retry(struct hfdl_channel *c);
static void run_due_retries(struct hfdl_channel *c);

#define HIST_LEN 32768                  // channel samples kept for retries (power of 2, ~6 s)
#define RETRY_PENDING_MAX 8
#define RECENT_MAX 8

#ifdef DATADUMPS
struct hfdl_dumps {
#ifdef COSTAS_DEBUG
	dumpfile_rf32 f_costas_dphi, f_costas_err;
	dumpfile_cf32 f_costas_out;
#endif
#ifdef SYMSYNC_DEBUG
	dumpfile_cf32 f_symsync_out;
#endif
#ifdef CHAN_DEBUG
	dumpfile_cf32 f_chan_out;
#endif
#ifdef MF_DEBUG
	dumpfile_cf32 f_mf_out;
#endif
#ifdef AGC_DEBUG
	dumpfile_cf32 f_agc_out;
	dumpfile_rf32 f_agc_gain, f_agc_rssi, f_noise_floor, f_sig_level;
#endif
#ifdef EQ_DEBUG
	dumpfile_cf32 f_eq_out;
#endif
#ifdef CORR_DEBUG
	dumpfile_rf32 f_corr_A1, f_corr_A2;
#endif
#ifdef DUMP_CONST
	uint64_t frame_id;
	FILE *consts;
#endif
};
#endif

struct hfdl_channel {
	struct block block;
	struct demod_params const *par;
	// demodulator state that persists between samples
	float corr_A1, corr_A2, corr_M1;
	float frame_symbol_cnt;         // float because it's used only in float calculations
	uint32_t noise_floor_sampling_clk;
#ifdef DATADUMPS
	struct hfdl_dumps *d;           // NULL in retry demodulators
#endif
	// retries: main demodulators keep recent samples and run their retry
	// demodulators over a burst they failed to decode
	bool is_retry;
	float complex *hist;
	struct hfdl_channel *retry[sizeof(Demod_retry) / sizeof(Demod_retry[0])];
	int32_t retry_cnt;
	struct { uint64_t due, a1; } pending[RETRY_PENDING_MAX];
	int32_t pending_cnt;
	int64_t recent[RECENT_MAX];     // start samples of frames recently output
	int32_t recent_idx;
	// retry demodulators: the frame found for the burst being retried
	int64_t target_start;
	bool result_ready;
	int32_t result_score;
	uint8_t *result_buf;
	size_t result_len;
	fft_channelizer channelizer;
	msresamp_crcf resampler;
	agc_crcf agc;
	costas loop;
	firfilt_crcf mf;
	eqlms_cccf eq;
	modem m[MODULATION_CNT];
	symsync_crcf ss;
	bsequence bits;
	bsequence user_data;
	cbuffercf training_symbols;
	cbuffercf data_symbols;
	cbuffercf current_buffer;
	descrambler descrambler;
	deinterleaver deinterleaver[M_SHIFT_CNT];
	void *viterbi_ctx[M_SHIFT_CNT];
	uint64_t symbol_cnt, sample_cnt;
	float resamp_rate;
	sampler_state s_state;
	framer_state fr_state;
	mod_arity data_mod_arity;
	mod_arity current_mod_arity;
	int32_t chan_freq;
	int32_t resampler_delay;
	int32_t symbols_wanted;
	int32_t search_retries;
	int32_t eq_train_seq_cnt;
	int32_t data_segment_cnt;
	int32_t train_bits_total;
	int32_t train_bits_bad;
	int32_t T_idx;
	int32_t M1;
	uint32_t bitmask;
	uint32_t symsync_out_idx;
	uint64_t a1_sample_cnt;         // sample_cnt when the current burst's A1 was found
	int64_t frame_start;            // sample_cnt at the start of the current frame
	// ls_eq: the LMS equaliser's input samples since A2, and for every training and
	// data symbol the index of the newest input sample when it was equalised
	float complex ls_x[LS_X_MAX];
	uint32_t ls_xn;
	uint32_t ls_train_idx[(9 + DATA_FRAME_CNT_DOUBLE_SLOT) * T_LEN];
	uint32_t ls_tn;
	uint32_t ls_data_idx[DATA_SYMBOLS_CNT_MAX];
	uint32_t ls_dn;
	// PDU metadata
	struct timeval pdu_timestamp;
	float freq_err_hz;
	float signal_level;
	float noise_floor;
};

/**********************************
 * Costas loop
 **********************************/

struct costas {
	float alpha, beta, phi, dphi, err;
};

static costas costas_cccf_create(float alpha, float beta_k) {
	NEW(struct costas, c);
	c->alpha = alpha;
	c->beta = beta_k * c->alpha * c->alpha;
	return c;
}

static void costas_cccf_destroy(costas c) {
	XFREE(c);
}

static void costas_cccf_execute(costas c, float complex in, float complex *out) {
	*out = in * cexpf(-I * c->phi);
}

static inline float branchless_limit(float x, float limit) {
	float x1 = fabsf(x + limit);
	float x2 = fabsf(x - limit);
	x1 -= x2;
	return 0.5 * x1;
}

static void costas_cccf_adjust(costas c, float err) {
	c->err = err;
	c->err = branchless_limit(c->err, 1.0f);
	c->phi += c->alpha * c->err;
	c->dphi += c->beta * c->err;
}

static void costas_cccf_step(costas c) {
	c->phi += c->dphi;
	if(c->phi > M_PI) {
		c->phi -= 2.0 * M_PI;
	} else if(c->phi < -M_PI) {
		c->phi += 2.0 * M_PI;
	}
}

static void costas_cccf_reset(costas c) {
	c->dphi = c->phi = 0.f;
}

/**********************************
 * Descrambler
 **********************************/

struct descrambler {
	msequence ms;
	uint32_t len;
	uint32_t pos;
};

static descrambler descrambler_create(uint32_t numbits, uint32_t genpoly, uint32_t init, uint32_t seq_len) {
	NEW(struct descrambler, d);
	d->ms = msequence_create(numbits, genpoly, init);
	d->len = seq_len;
	d->pos = 0;
	return d;
}

static void descrambler_destroy(descrambler d) {
	if(d != NULL) {
		msequence_destroy(d->ms);
		XFREE(d);
	}
}

static uint32_t descrambler_advance(descrambler d) {
	ASSERT(d);
	if(d->pos == d->len) {
		d->pos = 0;
		msequence_reset(d->ms);
	}
	d->pos++;
	return msequence_advance(d->ms);
}

// HFDL-specific descrambler
static descrambler hfdl_descrambler_create(void) {
	uint32_t numbits = 15;
	uint32_t seq_len = 120;
	uint32_t lfsr_init, lfsr_genpoly;
	// Ugly hack #1: liquid-dsp 1.6.0 broke backwards compatibility of msequence_create arguments
	// Ugly hack #2: liquid-dsp 1.7.0 broke backwards compatibility of values returned by liquid_libversion_number()
	// FIXME: this shall be computed by descrambler_create()
	if(liquid_libversion_number() > 1000000 && liquid_libversion_number() < 1006000) {
		lfsr_genpoly = 0x8002u;
		lfsr_init = 0x6959u;
	} else {
		lfsr_genpoly = 0x4001u;
		lfsr_init = 0x4d4bu;    // 0x6959u reversed
	}
	return descrambler_create(numbits, lfsr_genpoly, lfsr_init, seq_len);
}

/**********************************
 * Deinterleaver
 **********************************/

struct deinterleaver {
	uint8_t **table;
	int32_t row, col;
	int32_t column_cnt;
	int32_t push_column_shift;
};

#define DEINTERLEAVER_ROW_CNT 40
#define DEINTERLEAVER_POP_ROW_SHIFT 9

static deinterleaver deinterleaver_create(int32_t M1) {
	deinterleaver d = XCALLOC(DEINTERLEAVER_ROW_CNT, sizeof(struct deinterleaver));
	d->column_cnt = hfdl_frame_params[M1].data_segment_cnt * DATA_FRAME_LEN
		* hfdl_frame_params[M1].scheme / DEINTERLEAVER_ROW_CNT;
	d->table = XCALLOC(DEINTERLEAVER_ROW_CNT, sizeof(uint8_t *));
	for(int32_t i = 0; i < DEINTERLEAVER_ROW_CNT; i++) {
		d->table[i] = XCALLOC(d->column_cnt, sizeof(uint8_t));
	}
	d->push_column_shift = hfdl_frame_params[M1].deinterleaver_push_column_shift;
	debug_print(D_FRAME, "M1: %d column_cnt: %d total_size: %d column_shift: %d\n",
			M1, d->column_cnt, d->column_cnt * DEINTERLEAVER_ROW_CNT, d->push_column_shift);
	return d;
}

static void deinterleaver_destroy(deinterleaver d) {
	if(d) {
		for(int32_t i = 0; i < DEINTERLEAVER_ROW_CNT; i++) {
			XFREE(d->table[i]);
		}
		XFREE(d->table);
		XFREE(d);
	}
}

static void deinterleaver_push(deinterleaver d, uint8_t val) {
	debug_print(D_FRAME_DETAIL, "push:%d:%d:%hhu\n", d->row, d->col, val);
	d->table[d->row][d->col] = val;
	d->row++;
	if(d->row == DEINTERLEAVER_ROW_CNT) {
		d->row = 0;
		d->col++;
	}
	d->col -= d->push_column_shift;
	if(d->col < 0) {
		d->col += d->column_cnt;
	}
}

static uint8_t deinterleaver_pop(deinterleaver d) {
	uint8_t ret = d->table[d->row][d->col];
	debug_print(D_FRAME_DETAIL, "pop:%d:%d:%hhu\n", d->row, d->col, ret);
	d->row = (d->row + DEINTERLEAVER_POP_ROW_SHIFT) % DEINTERLEAVER_ROW_CNT;
	if(d->row == 0) {
		d->col++;
	}
	return ret;
}

static void deinterleaver_reset(deinterleaver d) {
	d->row = d->col = 0;
}

/**********************************
 * HFDL public routines
 **********************************/

void hfdl_init_globals(void) {
	modulation_scheme const schemes[MOD_ARITY_MAX + 1] = {
		[M_BPSK] = LIQUID_MODEM_BPSK, [M_PSK4] = LIQUID_MODEM_PSK4, [M_PSK8] = LIQUID_MODEM_PSK8
	};
	for(int32_t a = M_BPSK; a <= MOD_ARITY_MAX; a++) {
		modem m = modem_create(schemes[a]);
		for(uint32_t sym = 0; sym < (1u << a); sym++) {
			modem_modulate(m, sym, &Constellation[a][sym]);
		}
		modem_destroy(m);
	}
	uint8_t A_octets[] = {
		0b01011011,
		0b10111100,
		0b01110100,
		0b01010111,
		0b00000011,
		0b11011001,
		0b10001001,
		0b00111001,
		0b11110010,
		0b00001000,
		0b11010101,
		0b00110110,
		0b10010100,
		0b00101100,
		0b00110010,
		0b11111110
	};
	A_bs = bsequence_create(A_LEN);
	bsequence_init(A_bs, A_octets);

	uint32_t M1_bits[M1_LEN] = {
		0,1,1,1,0,1,1,0,1,1,1,1,0,1,0,0,0,1,0,1,1,0,0,
		1,0,1,1,1,1,1,0,0,0,1,0,0,0,0,0,0,1,1,0,0,1,1,0,1,1,
		0,0,0,1,1,1,0,0,1,1,1,0,1,0,1,1,1,0,0,0,0,1,0,0,1,1,
		0,0,0,0,0,1,0,1,0,1,0,1,1,0,1,0,0,1,0,0,1,0,1,0,0,1,
		1,1,1,0,0,1,0,0,0,1,1,0,1,0,1,0,0,0,0,1,1,1,1,1,1,1
	};

	size_t M_shifts[M_SHIFT_CNT] = { 72, 82, 113, 123, 61, 103, 93, 9 };
	for(int32_t shift = 0; shift < M_SHIFT_CNT; shift++) {
		M1[shift] = bsequence_create(M1_LEN);
		M2[shift] = bsequence_create(M2_LEN);
		for(int32_t j = 0; j < M1_LEN; j++) {
			bsequence_push(M1[shift], M1_bits[(M_shifts[shift]+j) % M1_LEN]);
		}
		for(int32_t j = 0; j < M2_LEN; j++) {
			bsequence_push(M2[shift], M1_bits[(M_shifts[shift]+j) % M1_LEN]);
		}
	}
	// symsync uses interpolator internally, so it needs MF filter taps
	// multipled by SPS
	// XXX: doesn't work correctly for a PFB with 16 filters - gain still 2x too low
	for(int32_t i = 0; i < HFDL_MF_TAPS_CNT; i++) {
		hfdl_matched_filter_interp[i] = hfdl_matched_filter[i] * SPS;
	}
}

struct block *hfdl_channel_create(int32_t sample_rate, int32_t pre_decimation_rate,
		float transition_bw, int32_t centerfreq, int32_t frequency) {
	NEW(struct hfdl_channel, c);
	c->resamp_rate = (float)(HFDL_SYMBOL_RATE * SPS) / ((float)sample_rate / (float)pre_decimation_rate);
	c->resampler = msresamp_crcf_create(c->resamp_rate, 60.0f);
	c->resampler_delay = (int32_t)ceilf(msresamp_crcf_get_delay(c->resampler));

	c->chan_freq = frequency;
	float freq_shift = (float)(centerfreq - (frequency + HFDL_SSB_CARRIER_OFFSET_HZ)) / (float)sample_rate;
	debug_print(D_DSP, "create: centerfreq=%d frequency=%d freq_shift=%f\n",
			centerfreq, frequency, freq_shift);

	c->channelizer = fft_channelizer_create(pre_decimation_rate, transition_bw, freq_shift);
	if(c->channelizer == NULL) {
		goto fail;
	}

	c->par = &Demod_main;
	demod_init(c);
	if(RETRY_MAX > 0) {
		c->hist = XCALLOC(HIST_LEN, sizeof(float complex));
		for(int32_t i = 0; i < RETRY_MAX; i++) {
			NEW(struct hfdl_channel, rc);
			rc->par = &Demod_retry[i];
			rc->is_retry = true;
			rc->chan_freq = frequency;
			demod_init(rc);
			c->retry[c->retry_cnt++] = rc;
		}
	}

	struct producer producer = { .type = PRODUCER_NONE };
	struct consumer consumer = { .type = CONSUMER_MULTI, .min_ru = 0 };
	c->block.producer = producer;
	c->block.consumer = consumer;
	c->block.thread_routine = hfdl_decoder_thread;

	return &c->block;
fail:
	XFREE(c);
	return NULL;
}

// The demodulator: everything after the channelizer and resampler. Retry
// demodulators have only this.
static void demod_init(struct hfdl_channel *c) {
	c->agc = agc_crcf_create();
	agc_crcf_set_bandwidth(c->agc, c->par->agc_bw);
	// Set the initial noise estimate to a very high value for faster convergence
	// (which is designed to be faster in downwards direction than upwards)
	c->noise_floor = 1.0f;

	c->loop = costas_cccf_create(c->par->costas_alpha, c->par->costas_beta_k);

	c->mf = firfilt_crcf_create(hfdl_matched_filter, HFDL_MF_TAPS_CNT);
	c->eq = eqlms_cccf_create_lowpass(c->par->eq_len, 0.45f);
	eqlms_cccf_set_bw(c->eq, c->par->eq_bw);

	c->m[M_BPSK] = modem_create(LIQUID_MODEM_BPSK);
	c->m[M_PSK4] = modem_create(LIQUID_MODEM_PSK4);
	c->m[M_PSK8] = modem_create(LIQUID_MODEM_PSK8);

	//c->ss = symsync_crcf_create(SPS, SYMSYNC_PFB_CNT, hfdl_matched_filter_interp, HFDL_MF_TAPS_CNT);
	c->ss = symsync_crcf_create_kaiser(SPS, HFDL_MF_SYMBOL_DELAY, 0.9f, SYMSYNC_PFB_CNT);
	symsync_crcf_set_lf_bw(c->ss, c->par->symsync_bw);
	symsync_crcf_set_output_rate(c->ss, 2);

	c->bits = bsequence_create(M1_LEN);
	c->training_symbols = cbuffercf_create(T_LEN);
	c->data_symbols = cbuffercf_create(DATA_SYMBOLS_CNT_MAX);
	c->descrambler = hfdl_descrambler_create();
	for(int32_t i = 0; i < M_SHIFT_CNT; i++) {
		c->deinterleaver[i] = deinterleaver_create(i);
		struct hfdl_params const p = hfdl_frame_params[i];
		int32_t user_data_bits_cnt = p.data_segment_cnt * DATA_FRAME_LEN * p.scheme / p.code_rate;
		debug_print(D_DSP, "user_data_bits_cnt[%d]: %d\n", i, user_data_bits_cnt);
		c->viterbi_ctx[i] = create_viterbi27(user_data_bits_cnt);
	}

	c->user_data = bsequence_create(DATA_SYMBOLS_CNT_MAX * MOD_ARITY_MAX);

	c->s_state = SAMPLER_EMIT_BITS;
	framer_reset(c);
}

void hfdl_channel_destroy(struct block *channel_block) {
	if(channel_block == NULL) {
		return;
	}
	struct hfdl_channel *c = container_of(channel_block, struct hfdl_channel, block);
	msresamp_crcf_destroy(c->resampler);
	fft_channelizer_destroy(c->channelizer);
	for(int32_t i = 0; i < c->retry_cnt; i++) {
		demod_destroy(c->retry[i]);
	}
	XFREE(c->hist);
	demod_destroy(c);
}

static void demod_destroy(struct hfdl_channel *c) {
	agc_crcf_destroy(c->agc);
	costas_cccf_destroy(c->loop);
	firfilt_crcf_destroy(c->mf);
	eqlms_cccf_destroy(c->eq);
	modem_destroy(c->m[M_BPSK]);
	modem_destroy(c->m[M_PSK4]);
	modem_destroy(c->m[M_PSK8]);
	symsync_crcf_destroy(c->ss);
	bsequence_destroy(c->bits);
	cbuffercf_destroy(c->training_symbols);
	cbuffercf_destroy(c->data_symbols);
	descrambler_destroy(c->descrambler);
	for(int32_t i = 0; i < M_SHIFT_CNT; i++) {
		deinterleaver_destroy(c->deinterleaver[i]);
		delete_viterbi27(c->viterbi_ctx[i]);
	}
	bsequence_destroy(c->user_data);
	XFREE(c->result_buf);
	XFREE(c);
}

void hfdl_print_summary(void) {
#ifdef DEBUG
	fprintf(stderr, "A1_found:\t\t%d\nA2_found:\t\t%d\nM1_found:\t\t%d\n",
			S.A1_found, S.A2_found, S.M1_found);
	fprintf(stderr, "A1_corr_avg:\t\t%4.3f\n", S.A1_found > 0 ? S.A1_corr_total / (float)S.A1_found : 0);
	fprintf(stderr, "A2_corr_avg:\t\t%4.3f\n", S.A2_found > 0 ? S.A2_corr_total / (float)S.A2_found : 0);
	fprintf(stderr, "M1_corr_avg:\t\t%4.3f\n", S.M1_found > 0 ? S.M1_corr_total / (float)S.M1_found : 0);
	fprintf(stderr, "train_bits_bad/total:\t%d/%d (%f%%)\n", S.train_bits_bad, S.train_bits_total,
			(float)S.train_bits_bad / (float)S.train_bits_total * 100.f);
#endif
}

int32_t hfdl_nf_stats_thread_start(struct block **channel_block_list, int32_t channel_cnt) {
	pthread_t nfstats_th;
	NEW(struct nf_stats_thread_ctx, ctx);
	ctx->channel_block_list = channel_block_list;
	ctx->channel_cnt = channel_cnt;
	int32_t ret = start_thread(&nfstats_th, noise_floor_stats_thread, ctx);
	return ret;
}

/**********************************
 * HFDL private routines
 **********************************/

#define chan_debug(fmt, ...) { \
	debug_print(D_DSP, "%d: " fmt, c->chan_freq / 1000, ##__VA_ARGS__); \
}
#define LEVEL_TO_DB(level) (20.0f * log10f(level))

// Rate of the channel's sample clock (c->sample_cnt), after resampling
#define CHANNEL_SAMPLE_RATE (HFDL_SYMBOL_RATE * SPS)

// Wall-clock time at which channel sample `sample` was received, going back
// from the newest sample
static struct timeval sample_time(struct hfdl_channel const *c, int64_t sample) {
	struct timeval now, ago;
	gettimeofday(&now, NULL);
	int64_t usec = ((int64_t)c->sample_cnt - sample) * 1000000 / CHANNEL_SAMPLE_RATE;
	ago.tv_sec = usec / 1000000;
	ago.tv_usec = usec % 1000000;
	timersub(&now, &ago, &now);
	return now;
}

// One channel sample through the demodulator
static void process_sample(struct hfdl_channel *c, float complex x) {
	float complex r, s;
	float complex symbols[3];
	uint32_t symbols_produced = 0;
	uint32_t bits = 0;
	int32_t M1_match = -1;
	static size_t const max_symbols_without_frame = 13 * SINGLE_SLOT_FRAME_LEN;
#ifdef AGC_DEBUG
	float gain, rssi;
#endif
	agc_crcf_execute(c->agc, x, &r);
#ifdef AGC_DEBUG
if(c->d != NULL) {
	gain = agc_crcf_get_gain(c->agc);
	rssi = agc_crcf_get_rssi(c->agc);
	dumpfile_rf32_write_value(c->d->f_agc_gain, c->sample_cnt, gain);
	dumpfile_rf32_write_value(c->d->f_agc_rssi, c->sample_cnt, rssi);
	dumpfile_cf32_write_value(c->d->f_agc_out, c->sample_cnt, r);
}
#endif
	firfilt_crcf_push(c->mf, r);
	firfilt_crcf_execute(c->mf, &s);
#ifdef MF_DEBUG
if(c->d != NULL) {
	dumpfile_cf32_write_value(c->d->f_mf_out, c->sample_cnt, s);
}
#endif
	// update noise floor estimate - every 255 samples, only when we aren't inside a frame
	if(c->fr_state == FRAMER_A1_SEARCH && (++c->noise_floor_sampling_clk & 0xFFu) == 0xFFu) {
		c->noise_floor = 0.65f * c->noise_floor +
			0.35f * fminf(c->noise_floor, agc_crcf_get_signal_level(c->agc)) + 1e-6f;
#ifdef AGC_DEBUG
if(c->d != NULL) {
		dumpfile_rf32_write_value(c->d->f_noise_floor, c->sample_cnt, c->noise_floor);
}
#endif
	}
	symsync_crcf_execute(c->ss, &s, 1, symbols, &symbols_produced);
	for(size_t i = 0; i < symbols_produced; i++, c->symsync_out_idx++) {
		costas_cccf_step(c->loop);
		costas_cccf_execute(c->loop, symbols[i], &r);
		if(c->fr_state == FRAMER_A1_SEARCH && (c->symsync_out_idx & 1)) {
			c->loop->dphi *= 1.f - c->par->costas_search_leak;
		}
		if(UNLIKELY(fabsf(c->loop->dphi) > COSTAS_RESET_DPHI && c->fr_state == FRAMER_A1_SEARCH)) {
			chan_debug("costas_dphi: %f, resetting control loops\n", c->loop->dphi);
			costas_cccf_reset(c->loop);
			symsync_crcf_reset(c->ss);
		}

		eqlms_cccf_push(c->eq, r);
		if(c->par->ls_eq && c->fr_state >= FRAMER_M1_SEARCH && c->ls_xn < LS_X_MAX) {
			c->ls_x[c->ls_xn++] = r;
		}
		if(!(c->symsync_out_idx & 1)) {
			continue;
		}
#ifdef SYMSYNC_DEBUG
if(c->d != NULL) {
		dumpfile_cf32_write_value(c->d->f_symsync_out, c->sample_cnt, symbols[i]);
}
#endif
#ifdef COSTAS_DEBUG
if(c->d != NULL) {
		dumpfile_rf32_write_value(c->d->f_costas_dphi, c->sample_cnt, c->loop->dphi);
		dumpfile_rf32_write_value(c->d->f_costas_err, c->sample_cnt, c->loop->err);
		dumpfile_cf32_write_value(c->d->f_costas_out, c->sample_cnt, r);
}
#endif
		eqlms_cccf_execute(c->eq, &s);
		if(c->par->ls_eq && c->ls_xn > 0) {
			if(c->fr_state == FRAMER_EQ_TRAIN && c->ls_tn < sizeof(c->ls_train_idx) / sizeof(uint32_t)) {
				c->ls_train_idx[c->ls_tn++] = c->ls_xn - 1;
			} else if((c->fr_state == FRAMER_DATA_1 || c->fr_state == FRAMER_DATA_2) &&
					c->ls_dn < DATA_SYMBOLS_CNT_MAX) {
				c->ls_data_idx[c->ls_dn++] = c->ls_xn - 1;
			}
		}
		if(c->fr_state == FRAMER_EQ_TRAIN) {
			eqlms_cccf_step(c->eq, T_seq[c->bitmask & 1][c->T_idx], s);
			c->T_idx++;
		}
#ifdef EQ_DEBUG
if(c->d != NULL) {
		dumpfile_cf32_write_value(c->d->f_eq_out, c->sample_cnt, s);
}
#endif
		modem_demodulate(c->m[c->current_mod_arity], s, &bits);
		costas_cccf_adjust(c->loop, modem_get_demodulator_phase_error(c->m[c->current_mod_arity]));
#ifdef DUMP_CONST
if(c->d != NULL) {
		if(c->fr_state >= FRAMER_EQ_TRAIN && Config.datadumps == true) {
			fprintf(c->d->consts, "frame%lu(end+1,1)=%f+%f*i;\n", c->d->frame_id,
					crealf(s), cimagf(s));
		}
}
#endif
		c->symbol_cnt++;
		if(UNLIKELY(c->symbol_cnt >= max_symbols_without_frame && c->fr_state == FRAMER_A1_SEARCH)) {
			chan_debug("Too long without a good frame (%" PRIu64 " symbols), resetting control loops\n",
					c->symbol_cnt);
			c->symbol_cnt = 0;
			costas_cccf_reset(c->loop);
			symsync_crcf_reset(c->ss);
		}

		if(c->s_state == SAMPLER_EMIT_BITS) {
			bits ^= c->bitmask;
			for(uint32_t b = 0; b < c->current_mod_arity; b++, bits >>= 1) {
				bsequence_push(c->bits, bits);
			}
		} else if(c->s_state == SAMPLER_EMIT_SYMBOLS) {
			ASSERT(cbuffercf_space_available(c->current_buffer) != 0);
			cbuffercf_push(c->current_buffer, s);
		} else {    // SKIP
					// NOOP
		}
		// Update signal level estimate - only when inside a frame
		if(c->fr_state > FRAMER_A1_SEARCH) {
			// Approximate averaging
			c->signal_level = (c->signal_level * c->frame_symbol_cnt + agc_crcf_get_signal_level(c->agc)) / (c->frame_symbol_cnt + 1.0f);
			c->frame_symbol_cnt += 1.0f;
#ifdef AGC_DEBUG
if(c->d != NULL) {
			dumpfile_rf32_write_value(c->d->f_sig_level, c->sample_cnt, c->signal_level);
}
#endif
		}
		if(c->symbols_wanted > 1) {
			c->symbols_wanted--;
			continue;
		}

		switch(c->fr_state) {
		case FRAMER_A1_SEARCH:
			c->corr_A1 = 2.0f * (float)bsequence_correlate(A_bs, c->bits) / (float)A_LEN - 1.0f;
#ifdef CORR_DEBUG
if(c->d != NULL) {
			dumpfile_rf32_write_value(c->d->f_corr_A1, c->sample_cnt, c->corr_A1);
}
#endif
			if(fabsf(c->corr_A1) > CORR_THRESHOLD_A1) {
				STATS_UPDATE(S.A1_found++);
				STATS_UPDATE(S.A1_corr_total += fabsf(c->corr_A1));
				c->bitmask = c->corr_A1 > 0.f ? 0 : ~0;
				c->signal_level = agc_crcf_get_signal_level(c->agc);
				c->frame_symbol_cnt = 1.0f;
				c->symbols_wanted = A_LEN;
				c->search_retries = 0;
				c->a1_sample_cnt = c->sample_cnt;
				c->fr_state++;
#ifdef DUMP_CONST
if(c->d != NULL) {
				c->d->frame_id = c->sample_cnt;
}
#endif
			}
			break;
		case FRAMER_A2_SEARCH:
			c->corr_A2 = 2.0f * (float)bsequence_correlate(A_bs, c->bits) / (float)A_LEN - 1.0f;
#ifdef CORR_DEBUG
if(c->d != NULL) {
			dumpfile_rf32_write_value(c->d->f_corr_A2, c->sample_cnt, c->corr_A2);
}
#endif
			if(fabsf(c->corr_A2) > CORR_THRESHOLD_A2) {
				// The frame started the length of the prekey and two
				// A sequences ago
				c->frame_start = (int64_t)c->sample_cnt - (PREKEY_LEN + 2 * A_LEN) * SPS;
				c->pdu_timestamp = sample_time(c, c->frame_start);
				chan_debug("A2 sequence found at sample %" PRIu64 " (corr=%f retry=%d costas_dphi=%f)\n",
						c->sample_cnt, c->corr_A2, c->search_retries, c->loop->dphi);
				c->freq_err_hz = c->loop->dphi * HFDL_SYMBOL_RATE / (2.0 * M_PI);
				STATS_UPDATE(S.A2_found++);
				STATS_UPDATE(S.A2_corr_total += fabsf(c->corr_A2));
				c->symbols_wanted = M1_LEN;
				c->search_retries = 0;
				c->fr_state = FRAMER_M1_SEARCH;
				statsd_increment_per_channel(c->chan_freq, "demod.preamble.A2_found");
			} else if(++c->search_retries >= MAX_SEARCH_RETRIES) {
				schedule_retry(c);
				framer_reset(c);
			}
			break;
		case FRAMER_M1_SEARCH:
			M1_match = match_sequence(M1, M_SHIFT_CNT, c->bits, &c->corr_M1);
			if(fabsf(c->corr_M1) > c->par->corr_threshold_m1) {
				chan_debug("M1 match at sample %" PRIu64 ": %d (corr=%f, costas_dphi=%f)\n",
						c->sample_cnt, M1_match, c->corr_M1, c->loop->dphi);
				statsd_increment_per_channel(c->chan_freq, "demod.preamble.M1_found");
				STATS_UPDATE(S.M1_found++);
				STATS_UPDATE(S.M1_corr_total += fabsf(c->corr_M1));
				c->data_segment_cnt = hfdl_frame_params[M1_match].data_segment_cnt;
				c->data_mod_arity = hfdl_frame_params[M1_match].scheme;
				c->M1 = M1_match;
				c->symbols_wanted = M2_LEN;
				c->search_retries = 0;
				c->fr_state = FRAMER_M2_SKIP;
				c->s_state = SAMPLER_SKIP;
			} else {
				chan_debug("M1 sequence unreliable (val=%d corr=%f)\n", M1_match, c->corr_M1);
				statsd_increment_per_channel(c->chan_freq, "demod.preamble.errors.M1_not_found");
				schedule_retry(c);
				framer_reset(c);
			}
			break;
		case FRAMER_M2_SKIP:
			cbuffercf_reset(c->training_symbols);
			c->symbols_wanted = T_LEN;
			c->eq_train_seq_cnt = 9;
			c->fr_state = FRAMER_EQ_TRAIN;
			c->s_state = SAMPLER_EMIT_SYMBOLS;
#ifdef DUMP_CONST
if(c->d != NULL) {
			if(Config.datadumps == true) {
				fprintf(c->d->consts, "frame%lu = [];\n", c->d->frame_id);
			}
}
#endif
			break;
		case FRAMER_EQ_TRAIN:
			ASSERT(cbuffercf_size(c->training_symbols) == T_LEN);
			compute_train_bit_error_cnt(c);
			cbuffercf_reset(c->training_symbols);
			if(c->eq_train_seq_cnt > 1) {               // next frame is training sequence
				c->eq_train_seq_cnt--;
				c->symbols_wanted = T_LEN;
				c->T_idx = 0;
			} else if(c->data_segment_cnt > 0) {        // next frame is data frame
				c->symbols_wanted = DATA_FRAME_LEN / 2;
				c->fr_state = FRAMER_DATA_1;
				c->current_mod_arity = c->data_mod_arity;
				c->current_buffer = c->data_symbols;
			} else {                                    // end of frame
				chan_debug("train_bits_bad: %d/%d (%f%%)\n",
						c->train_bits_bad, c->train_bits_total,
						(float)c->train_bits_bad / (float)c->train_bits_total * 100.f);
				decode_user_data(c);
				framer_reset(c);
				c->symbol_cnt = 0;
			}
			break;
		case FRAMER_DATA_1:
			c->symbols_wanted = DATA_FRAME_LEN / 2;
			c->fr_state = FRAMER_DATA_2;
			break;
		case FRAMER_DATA_2:
			c->data_segment_cnt--;
			c->current_mod_arity = M_BPSK;
			c->current_buffer = c->training_symbols;
			c->fr_state = FRAMER_EQ_TRAIN;
			c->eq_train_seq_cnt = 1;
			c->symbols_wanted = T_LEN;
			c->T_idx = 0;
			break;
		}
	}
}

static void *hfdl_decoder_thread(void *ctx) {
	ASSERT(ctx != NULL);
	struct block *block = ctx;
	struct hfdl_channel *c = container_of(block, struct hfdl_channel, block);

	// FIXME: post_input_size / post_decimation_rate ?
	float complex *channelizer_output = XCALLOC(c->channelizer->ddc->post_input_size, sizeof(float complex));
	size_t resampled_size = (c->channelizer->ddc->post_input_size + c->resampler_delay + 10) * c->resamp_rate;
	float complex *resampled = XCALLOC(resampled_size, sizeof(float complex));
	uint32_t resampled_cnt = 0;
	c->s_state = SAMPLER_EMIT_BITS;
	c->fr_state = FRAMER_A1_SEARCH;
#ifdef DATADUMPS
	c->d = XCALLOC(1, sizeof(struct hfdl_dumps));
#endif
#ifdef COSTAS_DEBUG
	c->d->f_costas_dphi = dumpfile_rf32_open("f_costas_dphi.rf32", NAN);
	c->d->f_costas_err = dumpfile_rf32_open("f_costas_err.rf32", NAN);
	c->d->f_costas_out = dumpfile_cf32_open("f_costas_out.cf32", NAN);
#endif
#ifdef SYMSYNC_DEBUG
	c->d->f_symsync_out = dumpfile_cf32_open("f_symsync_out.cf32", NAN);
#endif
#ifdef CHAN_DEBUG
	c->d->f_chan_out = dumpfile_cf32_open("f_chan_out.cf32", NAN);
#endif
#ifdef MF_DEBUG
	c->d->f_mf_out = dumpfile_cf32_open("f_mf_out.cf32", NAN);
#endif
#ifdef AGC_DEBUG
	c->d->f_agc_out = dumpfile_cf32_open("f_agc_out.cf32", NAN);
	c->d->f_agc_gain = dumpfile_rf32_open("f_agc_gain.rf32", NAN);
	c->d->f_agc_rssi = dumpfile_rf32_open("f_agc_rssi.rf32", NAN);
	c->d->f_noise_floor = dumpfile_rf32_open("f_noise_floor.rf32", NAN);
	c->d->f_sig_level = dumpfile_rf32_open("f_sig_level.rf32", NAN);
#endif
#ifdef EQ_DEBUG
	c->d->f_eq_out = dumpfile_cf32_open("f_eq_out.cf32", NAN);
#endif
#ifdef CORR_DEBUG
	c->d->f_corr_A1 = dumpfile_rf32_open("f_corr_A1.rf32", 0.f);
	c->d->f_corr_A2 = dumpfile_rf32_open("f_corr_A2.rf32", 0.f);
#endif
#ifdef DUMP_CONST
	if(Config.datadumps == true) {
		c->d->consts = fopen("const.m", "w");
		ASSERT(c->d->consts);
	}
#endif
	struct shared_buffer *input = &block->consumer.in->shared_buffer;

	while(true) {
		pthread_barrier_wait(input->consumers_ready);
		pthread_barrier_wait(input->data_ready);
		if(block_connection_is_shutdown_signaled(block->consumer.in)) {
			debug_print(D_MISC, "channel %d: Exiting (ordered shutdown)\n", c->chan_freq);
			break;
		}
		// FIXME: pass c->channelizer pointer to this function
		c->channelizer->shift_status = fastddc_inv_cc(input->buf, channelizer_output, c->channelizer->ddc,
				c->channelizer->inv_plan, c->channelizer->filtertaps_fft, c->channelizer->shift_status);
		msresamp_crcf_execute(c->resampler, channelizer_output, c->channelizer->shift_status.output_size,
				resampled, &resampled_cnt);
		if(resampled_cnt < 1) {
			debug_print(D_DSP, "ERROR: resampled_cnt is 0\n");
			continue;
		}
#ifdef CHAN_DEBUG
		dumpfile_cf32_write_block(c->d->f_chan_out, c->sample_cnt, resampled, resampled_cnt);
#endif
		for(size_t k = 0; k < resampled_cnt; k++) {
			if(c->hist != NULL) {
				c->hist[c->sample_cnt & (HIST_LEN - 1)] = resampled[k];
			}
			process_sample(c, resampled[k]);
			c->sample_cnt++;
			if(c->pending_cnt > 0) {
				run_due_retries(c);
			}
		}
	}
#ifdef COSTAS_DEBUG
	dumpfile_rf32_destroy(c->d->f_costas_dphi);
	dumpfile_rf32_destroy(c->d->f_costas_err);
	dumpfile_cf32_destroy(c->d->f_costas_out);
#endif
#ifdef SYMSYNC_DEBUG
	dumpfile_cf32_destroy(c->d->f_symsync_out);
#endif
#ifdef CHAN_DEBUG
	dumpfile_cf32_destroy(c->d->f_chan_out);
#endif
#ifdef MF_DEBUG
	dumpfile_cf32_destroy(c->d->f_mf_out);
#endif
#ifdef AGC_DEBUG
	dumpfile_cf32_destroy(c->d->f_agc_out);
	dumpfile_rf32_destroy(c->d->f_agc_gain);
	dumpfile_rf32_destroy(c->d->f_agc_rssi);
	dumpfile_rf32_destroy(c->d->f_sig_level);
	dumpfile_rf32_destroy(c->d->f_noise_floor);
#endif
#ifdef EQ_DEBUG
	dumpfile_cf32_destroy(c->d->f_eq_out);
#endif
#ifdef CORR_DEBUG
	dumpfile_rf32_destroy(c->d->f_corr_A1);
	dumpfile_rf32_destroy(c->d->f_corr_A2);
#endif
#ifdef DUMP_CONST
	if(Config.datadumps == true) {
		fclose(c->d->consts);
	}
#endif
#ifdef DATADUMPS
	XFREE(c->d);
#endif
	XFREE(channelizer_output);
	XFREE(resampled);
	block->running = false;
	return NULL;
}

static int32_t match_sequence(bsequence *templates, size_t template_cnt, bsequence bits, float *result_corr) {
	float max_corr = 0.f;
	int32_t max_idx = -1;
	int32_t seq_len = bsequence_get_length(bits);
	for(size_t idx = 0; idx < template_cnt; idx++) {
		float corr = fabsf(2.0f * (float)bsequence_correlate(templates[idx], bits) / (float)seq_len - 1.0f);
		if(corr > max_corr) {
			max_corr = corr;
			max_idx = idx;
		}
	}
	*result_corr = max_corr;
	return max_idx;
}

static void compute_train_bit_error_cnt(struct hfdl_channel *c) {
	uint32_t T_rx = 0, bit = 0;
	float complex s;
	for(int32_t i = 0; i < T_LEN; i++) {
		cbuffercf_pop(c->training_symbols, &s);
		modem_demodulate(c->m[M_BPSK], s, &bit);
		bit ^= (c->bitmask & 1);
		T_rx = (T_rx << 1) | bit;
	}
	int32_t error_cnt = count_bit_errors(T, T_rx);
	STATS_UPDATE(S.train_bits_total += T_LEN);
	STATS_UPDATE(S.train_bits_bad += error_cnt);
	c->train_bits_total += T_LEN;
	c->train_bits_bad += error_cnt;
}

static void sampler_reset(struct hfdl_channel *c) {
	symsync_crcf_reset(c->ss);
	c->s_state = SAMPLER_EMIT_BITS;
	c->bitmask = 0;
}

static void framer_reset(struct hfdl_channel *c) {
	c->fr_state = FRAMER_A1_SEARCH;
	c->symbols_wanted = 1;
	c->search_retries = 0;
	c->current_mod_arity = M_BPSK;
	c->train_bits_total = c->train_bits_bad = 0;
	c->ls_xn = c->ls_tn = c->ls_dn = 0;
	c->T_idx = 0;
	c->current_buffer = c->training_symbols;
	eqlms_cccf_reset(c->eq);
	cbuffercf_reset(c->data_symbols);
	cbuffercf_reset(c->training_symbols);
	bsequence_reset(c->user_data);
	for(int32_t i = 0; i < M_SHIFT_CNT; i++) {
		deinterleaver_reset(c->deinterleaver[i]);
	}
	sampler_reset(c);
}

/**********************************
 * Retries
 **********************************/

// 2: every CRC in the frame passed; 1: MPDU header passed but an LPDU didn't;
// 0: nothing usable. Mirrors the checks in mpdu.c / spdu.c / lpdu.c.
static int32_t frame_score(uint8_t *buf, size_t len) {
	if(len < 3) return 0;
	if(!(buf[0] & 1)) {                                         // SPDU
		return len >= 66 && hfdl_pdu_fcs_check(buf, 64u) ? 2 : 0;
	}
	uint8_t *end = buf + len;
	if(buf[0] & 0x2) {                                          // downlink MPDU
		uint32_t cnt = (buf[0] >> 2) & 0xF, hdr_len = 6 + cnt;
		if(len < hdr_len + 2 || !hfdl_pdu_fcs_check(buf, hdr_len)) return 0;
		uint8_t *data = buf + hdr_len + 2;
		for(uint32_t j = 0; j < cnt; j++) {
			uint32_t l = buf[6 + j] + 1;
			if(data + l > end || l < 3 || !hfdl_pdu_fcs_check(data, l - 2)) return 1;
			data += l;
		}
		return 2;
	}
	uint32_t ac_cnt = ((buf[0] & 0x70) >> 4) + 1, hdr_len = 2;  // uplink MPDU
	for(uint32_t i = 0; i < ac_cnt; i++) {
		if(len < hdr_len + 2) return 0;
		hdr_len += 2 + (buf[hdr_len + 1] >> 4);
	}
	if(len < hdr_len + 2 || !hfdl_pdu_fcs_check(buf, hdr_len)) return 0;
	uint8_t *hp = buf + 2, *data = buf + hdr_len + 2;
	for(uint32_t i = 0; i < ac_cnt; i++) {
		hp++;                                                   // aircraft ID
		uint32_t cnt = (*hp++ >> 4) & 0xF;
		for(uint32_t j = 0; j < cnt; j++) {
			uint32_t l = hp[j] + 1;
			if(data + l > end || l < 3 || !hfdl_pdu_fcs_check(data, l - 2)) return 1;
			data += l;
		}
		hp += cnt;
	}
	return 2;
}

// a retry's frame must start this close (0.25 s) to the burst being retried
#define RETRY_MATCH (CHANNEL_SAMPLE_RATE / 4)
// lead-in (0.3 s) before a burst's first symbol, for the loops to settle
#define RETRY_LEAD (CHANNEL_SAMPLE_RATE * 3 / 10)
// from A1 found to the end of the longest (double slot) frame
#define A1_TO_FRAME_END ((A_LEN + M1_LEN + M2_LEN + 9 * T_LEN + DATA_FRAME_CNT_DOUBLE_SLOT * (DATA_FRAME_LEN + T_LEN)) * SPS)
// wait this long (0.1 s) after the end of the longest frame before running a retry
#define RETRY_TAIL (CHANNEL_SAMPLE_RATE / 10)
// a retry still searching this long after the burst's A1 has missed the burst
#define A1_TO_PREAMBLE_END ((A_LEN + M1_LEN + 3 * T_LEN) * SPS)
// frame start of a burst whose A1 was found at sample a1
#define A1_TO_FRAME_START(a1) ((int64_t)(a1) - (PREKEY_LEN + A_LEN) * SPS)

static void remember_output(struct hfdl_channel *c, int64_t frame_start) {
	c->recent[c->recent_idx++ % RECENT_MAX] = frame_start;
}

static bool recently_output(struct hfdl_channel *c, int64_t frame_start) {
	for(int32_t i = 0; i < RECENT_MAX; i++) {
		if(llabs(c->recent[i] - frame_start) <= RETRY_MATCH) return true;
	}
	return false;
}

// Run retry demodulator rc, from fresh, over c's buffered samples from shortly
// before the burst whose A1 was at sample a1 up to sample end, looking for that
// burst's frame. True if it found one: it's in rc->result_*.
static bool run_retry(struct hfdl_channel *c, struct hfdl_channel *rc, uint64_t a1, uint64_t end) {
	int64_t start = A1_TO_FRAME_START(a1) - RETRY_LEAD;
	int64_t oldest = (int64_t)c->sample_cnt - HIST_LEN;       // older samples are gone
	if(start < oldest) start = oldest;
	if(start < 0) start = 0;
	agc_crcf_reset(rc->agc);
	costas_cccf_reset(rc->loop);
	firfilt_crcf_reset(rc->mf);
	framer_reset(rc);
	rc->symbol_cnt = 0;
	rc->symsync_out_idx = 0;
	rc->noise_floor = c->noise_floor;
	rc->noise_floor_sampling_clk = 0;
	rc->target_start = A1_TO_FRAME_START(a1);
	rc->result_ready = false;
	for(rc->sample_cnt = start; rc->sample_cnt < end && !rc->result_ready; rc->sample_cnt++) {
		process_sample(rc, c->hist[rc->sample_cnt & (HIST_LEN - 1)]);
		if(rc->sample_cnt > a1 + A1_TO_PREAMBLE_END && rc->fr_state == FRAMER_A1_SEARCH) {
			break;
		}
	}
	return rc->result_ready;
}

// Try the retry demodulators in turn on the burst whose A1 was at sample a1. The
// main demodulator's frame for it scored `score` (-1: none). Returns the retry
// demodulator holding a better frame, or NULL.
static struct hfdl_channel *retry_burst(struct hfdl_channel *c, uint64_t a1, int32_t score) {
	struct hfdl_channel *best = NULL;
	int32_t best_score = score;
	for(int32_t i = 0; i < c->retry_cnt && best_score < 2; i++) {
		struct hfdl_channel *rc = c->retry[i];
		if(run_retry(c, rc, a1, c->sample_cnt) && rc->result_score > best_score) {
			best = rc;
			best_score = rc->result_score;
		}
	}
	if(best != NULL) {
		best->pdu_timestamp = sample_time(c, best->frame_start);
	}
	return best;
}

static void finish_frame(struct hfdl_channel *c, uint8_t *buf, size_t len) {
	int32_t score = frame_score(buf, len);
	if(c->is_retry) {
		// a retry demodulator keeps only the frame of the burst it was sent after
		if(llabs(c->frame_start - c->target_start) <= RETRY_MATCH) {
			XFREE(c->result_buf);
			c->result_buf = XCALLOC(len, sizeof(uint8_t));
			memcpy(c->result_buf, buf, len);
			c->result_len = len;
			c->result_score = score;
			c->result_ready = true;
		}
		return;
	}
	if(score < 2 && c->retry_cnt > 0) {
		struct hfdl_channel *rc = retry_burst(c, c->a1_sample_cnt, score);
		if(rc != NULL) {
			dispatch_pdu(rc, rc->result_buf, rc->result_len);
			remember_output(c, c->frame_start);
			return;
		}
	}
	dispatch_pdu(c, buf, len);
	remember_output(c, c->frame_start);
}

// A burst lost before demodulation: retry it once its whole frame can have arrived
static void schedule_retry(struct hfdl_channel *c) {
	if(c->retry_cnt == 0 || c->pending_cnt >= RETRY_PENDING_MAX) {
		return;
	}
	c->pending[c->pending_cnt].a1 = c->a1_sample_cnt;
	c->pending[c->pending_cnt].due = c->a1_sample_cnt + A1_TO_FRAME_END + RETRY_TAIL;
	c->pending_cnt++;
}

static void run_due_retries(struct hfdl_channel *c) {
	while(c->pending_cnt > 0 && c->sample_cnt >= c->pending[0].due) {
		uint64_t a1 = c->pending[0].a1;
		memmove(&c->pending[0], &c->pending[1], (c->pending_cnt - 1) * sizeof(c->pending[0]));
		c->pending_cnt--;
		if(recently_output(c, A1_TO_FRAME_START(a1))) {
			continue;           // the main demodulator got this burst after all
		}
		struct hfdl_channel *rc = retry_burst(c, a1, -1);
		if(rc != NULL && rc->result_score > 0 && !recently_output(c, rc->frame_start)) {
			dispatch_pdu(rc, rc->result_buf, rc->result_len);
			remember_output(c, rc->frame_start);
		}
	}
}

// Solve the n x n complex system A w = b in place (Gaussian elimination, partial
// pivoting). Returns false if A is singular.
static bool solve_complex(float complex *A, float complex *b, float complex *w, int32_t n) {
	for(int32_t k = 0; k < n; k++) {
		int32_t piv = k;
		for(int32_t i = k + 1; i < n; i++) {
			if(cabsf(A[i * n + k]) > cabsf(A[piv * n + k])) piv = i;
		}
		if(cabsf(A[piv * n + k]) < 1e-12f) return false;
		if(piv != k) {
			for(int32_t j = 0; j < n; j++) {
				float complex t = A[k * n + j]; A[k * n + j] = A[piv * n + j]; A[piv * n + j] = t;
			}
			float complex t = b[k]; b[k] = b[piv]; b[piv] = t;
		}
		for(int32_t i = k + 1; i < n; i++) {
			float complex f = A[i * n + k] / A[k * n + k];
			for(int32_t j = k; j < n; j++) A[i * n + j] -= f * A[k * n + j];
			b[i] -= f * b[k];
		}
	}
	for(int32_t i = n - 1; i >= 0; i--) {
		float complex acc = b[i];
		for(int32_t j = i + 1; j < n; j++) acc -= A[i * n + j] * w[j];
		w[i] = acc / A[i * n + i];
	}
	return true;
}

#define LS_LEN 3                // least-squares equaliser taps (half-symbol spaced)
#define LS_WIN 5                // training sequences used each side of a data segment
#define LS_LAMBDA 0.01f         // ridge regularisation, relative to the number of training symbols

// The LS_LEN equaliser input samples for the symbol whose newest LMS input sample
// was e, centred where the LMS equaliser (eq_len taps, centre tap initialised) puts
// the symbol. Samples after e are fine: the whole burst is buffered. NULL near the edges.
static float complex const *ls_window(struct hfdl_channel *c, uint32_t e) {
	int64_t start = (int64_t)e - (c->par->eq_len - 1) / 2 - (LS_LEN - 1) / 2;
	if(start < 0 || start + LS_LEN > (int64_t)c->ls_xn) return NULL;
	return &c->ls_x[start];
}

// Least-squares equaliser taps for data segment seg, from the training sequences
// LS_WIN either side of it. False if they can't be solved.
static bool ls_taps(struct hfdl_channel *c, int32_t seg, float complex *w) {
	int32_t const L = LS_LEN;
	int32_t ntrain = c->ls_tn / T_LEN;
	int32_t first = 8 + seg - (LS_WIN - 1), last = 9 + seg + (LS_WIN - 1);
	if(first < 0) first = 0;
	if(last > ntrain - 1) last = ntrain - 1;
	float complex A[LS_LEN * LS_LEN] = { 0 }, b[LS_LEN] = { 0 };
	int32_t n = 0;
	for(int32_t t = first; t <= last; t++) {
		for(int32_t i = 0; i < T_LEN; i++) {
			float complex const *x = ls_window(c, c->ls_train_idx[t * T_LEN + i]);
			if(x == NULL) continue;
			float complex r = T_seq[c->bitmask & 1][i];
			for(int32_t p = 0; p < L; p++) {
				for(int32_t q = 0; q < L; q++) A[p * L + q] += conjf(x[p]) * x[q];
				b[p] += conjf(x[p]) * r;
			}
			n++;
		}
	}
	if(n < L) return false;
	for(int32_t p = 0; p < L; p++) A[p * L + p] += LS_LAMBDA * n;
	return solve_complex(A, b, w, L);
}

// Soft bits for a symbol from its distances to the constellation points (max-log
// LLR with a fixed noise variance), MSB first as liquid-dsp orders soft bits
#define SOFT_BIT_SCALE 60.f     // soft bit = 127.5 + SOFT_BIT_SCALE * LLR
static void distance_soft_bits(float complex symbol, int32_t arity, uint8_t *soft_bits) {
	uint32_t npts = 1u << arity;
	float dist[1 << MOD_ARITY_MAX];
	for(uint32_t p = 0; p < npts; p++) {
		float complex e = symbol - Constellation[arity][p];
		dist[p] = crealf(e * conjf(e));
	}
	for(int32_t j = 0; j < arity; j++) {
		uint32_t mask = 1u << (arity - 1 - j);
		float d0 = INFINITY, d1 = INFINITY;
		for(uint32_t p = 0; p < npts; p++) {
			if(p & mask) { if(dist[p] < d1) d1 = dist[p]; }
			else         { if(dist[p] < d0) d0 = dist[p]; }
		}
		float v = 127.5f + SOFT_BIT_SCALE * (d0 - d1);
		soft_bits[j] = v <= 0.f ? 0 : v >= 255.f ? 255 : (uint8_t)lrintf(v);
	}
}

static void decode_user_data(struct hfdl_channel *c) {
#define deinterleaver_table_size(d) (uint32_t)((d)->column_cnt * DEINTERLEAVER_ROW_CNT)
	static float const phase_flip[2] = { [0] = 1.0f, [1] = -1.0f };
	int32_t M1 = c->M1;
	uint32_t num_symbols = hfdl_frame_params[M1].data_segment_cnt * DATA_FRAME_LEN;
	ASSERT(num_symbols == cbuffercf_size(c->data_symbols));
	uint32_t num_encoded_bits = num_symbols * c->data_mod_arity;
	chan_debug("got %d user data symbols, deinterleaver table size: %u bitmask: 0x%x\n", num_symbols,
			deinterleaver_table_size(c->deinterleaver[M1]), c->bitmask);
	ASSERT(num_encoded_bits == deinterleaver_table_size(c->deinterleaver[M1]));
	uint32_t bits = 0;
	uint32_t descrambler_bit = 0;
	float complex symbol;
	uint8_t soft_bits[c->data_mod_arity];
	modem data_modem = c->m[c->data_mod_arity];
	int32_t const arity = c->data_mod_arity;
	// Re-equalise with least squares only if every data symbol's input samples were kept
	bool use_ls = c->par->ls_eq && c->ls_dn == num_symbols && c->ls_xn < LS_X_MAX;
	float complex ls_w[LS_LEN];
	bool ls_ok = false;
	for(uint32_t i = 0; i < num_symbols; i++) {
		cbuffercf_pop(c->data_symbols, &symbol);
		if(use_ls) {
			if(i % DATA_FRAME_LEN == 0) {
				ls_ok = ls_taps(c, i / DATA_FRAME_LEN, ls_w);
			}
			float complex const *x = ls_window(c, c->ls_data_idx[i]);
			if(ls_ok && x != NULL) {
				symbol = 0.f;
				for(int32_t q = 0; q < LS_LEN; q++) symbol += ls_w[q] * x[q];
			}
		}
		descrambler_bit = descrambler_advance(c->descrambler);
		// Flip symbol phase by M_PI when descrambler outputs 1
		// Flip symbol phase by M_PI when Costas loop synced in an opposite phase
		symbol *= phase_flip[descrambler_bit] * phase_flip[c->bitmask & 1];
		if(c->par->distance_soft_bits) {
			distance_soft_bits(symbol, arity, soft_bits);
		} else {
			modem_demodulate_soft(data_modem, symbol, &bits, soft_bits);
		}
		for(int32_t j = 0; j < arity; j++) {
			deinterleaver_push(c->deinterleaver[M1], soft_bits[j]);
		}
	}
#define CONV_CODE_RATE 2
	uint32_t viterbi_input_len = num_encoded_bits;
	// When FEC rate is 1/4, every chip is transmitted twice, so we take mean value of them
	if(hfdl_frame_params[M1].code_rate == 4) {
		viterbi_input_len /= 2;
	}
	uint8_t viterbi_input[viterbi_input_len];
	if(hfdl_frame_params[M1].code_rate == 4) {
		uint8_t a, b;
		for(uint32_t i = 0; i < viterbi_input_len; i++) {
			a = deinterleaver_pop(c->deinterleaver[M1]);
			b = deinterleaver_pop(c->deinterleaver[M1]);
			// Average without overflow (http://aggregate.org/MAGIC/#Average%20of%20Integers)
			viterbi_input[i] = (a & b) + ((a ^ b) >> 1);
		}
	} else {    // code_rate == 2
		for(uint32_t i = 0; i < viterbi_input_len; i++) {
			viterbi_input[i] = deinterleaver_pop(c->deinterleaver[M1]);
		}
	}
	debug_print_buf_hex(D_FRAME_DETAIL, viterbi_input, viterbi_input_len, "viterbi_input:\n");

	void *v = c->viterbi_ctx[M1];
	uint32_t viterbi_output_len = viterbi_input_len / CONV_CODE_RATE;
	uint32_t viterbi_output_len_octets = viterbi_output_len / 8 + (viterbi_output_len % 8 != 0 ? 1 : 0);
	uint8_t viterbi_output[viterbi_output_len_octets];
	init_viterbi27(v, 0);
	update_viterbi27_blk(v, viterbi_input, viterbi_output_len);
	chainback_viterbi27(v, viterbi_output, viterbi_output_len, 0);
	debug_print(D_FRAME, "code_rate: 1/%d num_encoded_bits: %u viterbi_input_len: %u viterbi_output_len: %u, viterbi_output_len_octets: %u\n",
			hfdl_frame_params[M1].code_rate, num_encoded_bits, viterbi_input_len, viterbi_output_len, viterbi_output_len_octets);
	debug_print_buf_hex(D_FRAME_DETAIL, viterbi_output, viterbi_output_len_octets, "viterbi_output:\n");
	for(uint32_t i = 0; i < viterbi_output_len_octets; i++) {
		viterbi_output[i] = REVERSE_BYTE(viterbi_output[i]);
	}
	debug_print_buf_hex(D_FRAME_DETAIL, viterbi_output, viterbi_output_len_octets, "viterbi_output (reversed):\n");
	finish_frame(c, viterbi_output, viterbi_output_len_octets);
}

static void dispatch_pdu(struct hfdl_channel *c, uint8_t *buf, size_t len) {
	struct metadata *m = hfdl_pdu_metadata_create();
	struct hfdl_pdu_metadata *hm = container_of(m, struct hfdl_pdu_metadata, metadata);
	hm->version = 1;
	hm->freq = c->chan_freq;
	hm->freq_err_hz = c->freq_err_hz;
	hm->rssi = LEVEL_TO_DB(c->signal_level);
	hm->noise_floor = LEVEL_TO_DB(c->noise_floor);
	m->rx_timestamp.tv_sec = c->pdu_timestamp.tv_sec;
	m->rx_timestamp.tv_usec = c->pdu_timestamp.tv_usec;

	ASSERT(c->M1 >= 0);
	ASSERT(c->M1 < M_SHIFT_CNT);
	struct hfdl_params const *p = &hfdl_frame_params[c->M1];
	hm->bit_rate = HFDL_SYMBOL_RATE * p->scheme / p->code_rate *
		DATA_FRAME_LEN / (DATA_FRAME_LEN + T_LEN);
	hm->slot = p->data_segment_cnt == DATA_FRAME_CNT_SINGLE_SLOT ? 'S' : 'D';

	uint32_t flags = 0;
	uint8_t *copy = XCALLOC(len, sizeof(uint8_t));
	memcpy(copy, buf, len);
	pdu_decoder_queue_push(m, octet_string_new(copy, len), flags);
}

static void *noise_floor_stats_thread(void *ctx) {
	ASSERT(ctx != NULL);
	struct nf_stats_thread_ctx *nfctx = ctx;
	int32_t channel_cnt = nfctx->channel_cnt;
	struct hfdl_channel *channels[channel_cnt];
	for(int32_t i = 0; i < channel_cnt; i++) {
		channels[i] = container_of(nfctx->channel_block_list[i], struct hfdl_channel, block);
	}
	while(true) {
		sleep(Config.nf_stats_interval);
		for(int32_t i = 0; i < channel_cnt; i++) {
			float nf = LEVEL_TO_DB(channels[i]->noise_floor);
			// Can't report float as a StatsD gauge - only integers are supported.
			// What's more, submitting a negative value causes the gauge to be
			// subtracted from the current value, rather than set to the given value.
			// As a workaround, noise floor is report in tenths of dBFS, positive.
			if(nf <= 0.f) {
				statsd_set_per_channel(channels[i]->chan_freq, "noise_floor",
						(size_t)fabsf(roundf(nf * 10.f)));
			}
		}
	}
	return NULL;
}
