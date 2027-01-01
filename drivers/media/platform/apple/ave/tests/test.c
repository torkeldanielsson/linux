// SPDX-License-Identifier: GPL-2.0-only
static const struct ave_coproc_regs test_regs;
static const struct ave_variant test_variant = {
	.lfs_ref_scale = 2,
#ifndef TEST_BASELINE
	.boot_qualified = true,
	.regs = &test_regs,
#endif
};

static void params(struct ave_params *p, unsigned int codec, u32 w, u32 h)
{
	memset(p, 0, sizeof(*p));
	p->codec = codec;
	p->width = w;
	p->height = h;
	p->cw = ALIGN(w, 16);
	p->ch = ALIGN(h, 16);
	p->stride = ALIGN(w, 64);
	p->mbs = p->cw / 16 * (p->ch / 16);
	p->fps_num = 30;
	p->fps_int = 30;
	p->fps_den = 1;
	p->bframes = true;
	p->refs = 5;
	p->slots = 5;
	p->gop = 30;
	p->rc_mode = 4;
	p->bitrate = 4000000;
	p->limit_bytes = 1000000;
	p->max_qp = 51;
	p->profile = codec == 1 ? 4 : 1;
	p->level = codec == 1 ? 12 : 6;
	p->coded_cap =
		max(ALIGN(3 * (codec == 2 ? ALIGN(w, 32) : p->cw) * p->ch / 2,
			  SZ_16K),
		    0x3c000U);
}

static void start(struct ave_ctx *ctx)
{
	assert(ave_sess_alloc(ctx->ave, ctx->sess) == 0);
	assert(ave_cmd_open(ctx) == 0);
	assert(ave_cmd_start(ctx) == 0);
}

static void frame(struct ave_ctx *ctx, unsigned int slot, bool force)
{
	struct vb2_v4l2_buffer src = {};

	assert(ave_cmd_process(ctx, slot, &src, 0x10012340000ULL, 0,
			       ctx->sess->p.bitrate, force, false) == 0);
}

#ifndef TEST_BASELINE
static void check_idr_interval(const struct ave_fw_layout *layout, u32 codec,
			       bool bframes, u32 requested, u32 expected)
{
	struct ave_dev dev = { .variant = &test_variant, .layout = layout };
	struct ave_session session = {};
	struct ave_ctx ctx = { .ave = &dev, .sess = &session };

	params(&session.p, codec, 640, 360);
	session.p.bframes = bframes;
	session.p.reorder_off = !bframes;
	session.p.refs = bframes ? 5 : 2;
	session.p.slots = bframes ? 5 : 3;
	session.p.gop = requested;
	start(&ctx);
	assert(get_unaligned_le32(wire + layout->start[codec - 1].idr_interval) ==
	       expected);
	ave_sess_free_bufs(&dev, &session);
}

/* The set that the slice after 2048 pictures names: the previous picture. */
static void hevc_reference_set(void)
{
	struct ave_dev dev = { .variant = &test_variant,
			       .layout = &ave_layout_t6050_26b123 };

	for (unsigned int bframes = 0; bframes < 2; bframes++) {
		struct ave_session session = {};
		struct ave_ctx ctx = { .ave = &dev, .sess = &session };

		params(&session.p, AVE_CODEC_HEVC, 640, 360);
		session.p.bframes = bframes;
		start(&ctx);
		assert(get_unaligned_le32(wire + 0xe0d8) == !bframes);
		assert(get_unaligned_le32(wire + 0xe10c) == !bframes);
		assert(get_unaligned_le32(wire + 0xe110) == 0);
		assert(wire[0xe134] == !bframes);
		assert(get_unaligned_le32(wire + 0xe1bc) == (bframes ? 0 : U32_MAX));
		assert(get_unaligned_le32(wire + 0xe23c) == !bframes);
		ave_sess_free_bufs(&dev, &session);
	}
	check_idr_interval(ave_layout_for_crc(AVE_FW_TEXT_CRC_T6050_26B123),
			   AVE_CODEC_HEVC, false, 65535, 65535);
	/* These have the same commands, but nobody has checked the set there. */
	check_idr_interval(ave_layout_for_crc(AVE_FW_TEXT_CRC_T6050_26B8125),
			   AVE_CODEC_HEVC, false, 65535, 2048);
	check_idr_interval(ave_layout_for_crc(AVE_FW_TEXT_CRC_T8142_26B123),
			   AVE_CODEC_HEVC, false, 65535, 2048);
}

static void t6050_avc_metadata(u32 width, u32 height, size_t luma)
{
	struct ave_dev dev = { .variant = &test_variant,
			       .layout = &ave_layout_t6050_26b123 };
	struct ave_session session = {};

	params(&session.p, AVE_CODEC_H264, width, height);
	assert(ave_sess_alloc(&dev, &session) == 0);
	assert(session.ref_b[0].size == luma);
	assert(session.ref_b[0].alloc == luma * 5 / 4);
	assert(session.ref_f[0].size == luma / 4);
	ave_sess_free_bufs(&dev, &session);
}

static struct ave_session *stopped_session(struct ave_dev *dev, u32 codec, u32 w,
					   u32 h, bool clean)
{
	struct ave_session *sess = calloc(1, sizeof(*sess));

	assert(sess);
	params(&sess->p, codec, w, h);
	assert(ave_sess_alloc(dev, sess) == 0);
	assert(sess->held);
	sess->handed = true;
	sess->clean = clean;
	/* What it leaves behind must not reach the next session. */
	for (unsigned int i = 0; i < sess->p.refs; i++)
		if (sess->ref_b[i].cpu && !sess->ref_b[i].attrs)
			memset(sess->ref_b[i].cpu, 0x5a, sess->ref_b[i].size);
	mutex_lock(&dev->hw_lock);
	ave_sess_quarantine(dev, sess);
	mutex_unlock(&dev->hw_lock);
	return sess;
}

static void drop_stopped(struct ave_dev *dev)
{
	struct ave_session *sess;

	while ((sess = dev->failed_sessions)) {
		dev->failed_sessions = sess->failed_next;
		ave_sess_free_bufs(dev, sess);
		kfree(sess->codec_state);
		kfree(sess);
	}
	dev->failed_count = 0;
}

/*
 * A new session takes over the memory of one that was closed, at the same
 * addresses and zeroed, and only if the Close was answered and the firmware
 * is known to be done with it.
 */
static void stopped_memory(void)
{
	static const u32 untested[] = {
		AVE_FW_TEXT_CRC_T6050_26B8125, AVE_FW_TEXT_CRC_T8142_26B123,
		AVE_FW_TEXT_CRC_T8132_26B123,
	};
	struct ave_dev dev = { .variant = &test_variant,
			       .layout = &ave_layout_t6050_26b123 };
	unsigned int allocs;
	u64 held;

	for (unsigned int codec = 1; codec <= 2; codec++) {
		struct ave_session next = {}, small = {}, *old;

		/* The same settings again: nothing new, nothing left over. */
		old = stopped_session(&dev, codec, 1920, 1080, true);
		held = old->held;
		assert(dev.failed_count == 1 && old->reusable);
		allocs = alloc_count;
		params(&next.p, codec, 1920, 1080);
		assert(ave_sess_alloc(&dev, &next) == 0);
		assert(alloc_count == allocs && next.second_hand && next.held == held);
		assert(!dev.failed_sessions && !dev.failed_count);
		for (unsigned int i = 0; i < next.p.refs; i++)
			for (size_t k = 0; next.ref_b[i].cpu && k < next.ref_b[i].alloc; k++)
				assert(!((u8 *)next.ref_b[i].cpu)[k]);
		ave_sess_free_bufs(&dev, &next);

		/* A much smaller one leaves the large buffers alone. */
		old = stopped_session(&dev, codec, 3840, 2160, true);
		held = old->held;
		params(&small.p, codec, 640, 360);
		assert(ave_sess_alloc(&dev, &small) == 0);
		assert(dev.failed_sessions == old && dev.failed_count == 1);
		mutex_lock(&dev.hw_lock);
		assert(ave_sess_stopped_bytes(&dev) == old->held && old->held > held / 2);
		mutex_unlock(&dev.hw_lock);
		ave_sess_free_bufs(&dev, &small);
		drop_stopped(&dev);

		/*
		 * Past the stopped limit beside a running stream, a mismatched
		 * session fails without allocating new buffers, while one that
		 * matches takes over a stopped session and succeeds.
		 */
		old = stopped_session(&dev, codec, 3840, 2160, false);
		held = old->held + stopped_session(&dev, codec, 3840, 2160, true)->held;
		dev.sessions[0] = (struct ave_ctx *)1;
		allocs = alloc_count;
		old = calloc(1, sizeof(*old));
		assert(old);
		params(&old->p, codec, 640, 360);
		assert(ave_sess_alloc(&dev, old) == -EBUSY && alloc_count == allocs);
		assert(old->second_hand);
		mutex_lock(&dev.hw_lock);
		ave_sess_quarantine(&dev, old);
		assert(ave_sess_stopped_bytes(&dev) == held);
		mutex_unlock(&dev.hw_lock);
		memset(&next, 0, sizeof(next));
		params(&next.p, codec, 3840, 2160);
		assert(ave_sess_alloc(&dev, &next) == 0 && alloc_count == allocs);
		assert(dev.failed_count == 1 && next.held + dev.failed_sessions->held == held);
		dev.sessions[0] = NULL;
		ave_sess_free_bufs(&dev, &next);
		drop_stopped(&dev);

		/* Not after an unanswered Close, not where it was never tested. */
		old = stopped_session(&dev, codec, 1280, 720, false);
		assert(!old->reusable);
		memset(&next, 0, sizeof(next));
		params(&next.p, codec, 1280, 720);
		assert(ave_sess_alloc(&dev, &next) == 0);
		assert(!next.second_hand && dev.failed_sessions == old);
		ave_sess_free_bufs(&dev, &next);
		drop_stopped(&dev);

		for (unsigned int i = 0; i < ARRAY_SIZE(untested); i++) {
			dev.layout = ave_layout_for_crc(untested[i]);
			old = stopped_session(&dev, codec, 640, 360, true);
			assert(!old->reusable && old->clean);
			old = stopped_session(&dev, codec, 640, 360, true);
			assert(!old->reusable && dev.failed_count == 2);
			dev.sessions[0] = (struct ave_ctx *)1;
			allocs = alloc_count;
			memset(&small, 0, sizeof(small));
			params(&small.p, codec, 640, 360);
			assert(ave_sess_alloc(&dev, &small) == -EBUSY && alloc_count == allocs);
			dev.sessions[0] = NULL;
			drop_stopped(&dev);
		}
		dev.layout = &ave_layout_t6050_26b123;
	}
	assert(alloc_count == free_count);
	puts("ok: memory of stopped sessions, taken over zeroed or left alone");
}

/* Where the encoder looks for the record of the block at @col, @row. */
static u32 block_record(u32 cols, u32 rows, u32 group, u32 lag, u32 col, u32 row)
{
	u32 when = cols * (row / group) + col + lag * (row % group);
	u32 index = 0;

	for (u32 r = 0; r < rows; r++)
		for (u32 c = 0; c < cols; c++) {
			u32 t = cols * (r / group) + c + lag * (r % group);

			index += t < when || (t == when && r % group < row % group);
		}
	return index;
}

static void block_maps(void)
{
	static const u32 sizes[][2] = {
		{ 128, 96 }, { 336, 240 }, { 640, 368 }, { 720, 1280 },
	};

	for (unsigned int codec = 1; codec <= 2; codec++)
		for (unsigned int i = 0; i < ARRAY_SIZE(sizes); i++) {
			bool hevc = codec == AVE_CODEC_HEVC;
			u32 block = hevc ? 32 : 16, words = hevc ? 8 : 4;
			struct ave_params p;
			u32 cols, rows;
			__le32 *map;

			params(&p, codec, sizes[i][0], sizes[i][1]);
			cols = DIV_ROUND_UP(p.cw, block);
			rows = DIV_ROUND_UP(p.ch, block);
			assert(ave_block_map_size(&p) == cols * rows * words * 4);
			map = malloc(ave_block_map_size(&p));
			ave_block_map_fill(&p, map, 2, 3);
			for (u32 r = 0; r < rows; r++)
				for (u32 c = 0; c < cols; c++) {
					const __le32 *rec = map + words *
						block_record(cols, rows, hevc ? 2 : 4,
							     hevc ? 1 : 2, c, r);

					if (hevc) {
						assert(rec[0] == (r == 2 ? 0x1fffff : 0));
						assert(!rec[1]);
						assert(rec[2] == U32_MAX && rec[6] == U32_MAX);
						assert(rec[7] == 0xff);
					} else {
						assert(rec[0] == (r == 2 ? 0xfc01 : 0xfc00));
						assert(!rec[1] && !rec[2] && !rec[3]);
					}
				}
			free(map);

			/* Every sweep covers each row, and never leaves a gap. */
			for (p.intra_refresh = 1; p.intra_refresh < 200; p.intra_refresh++) {
				u32 clean = 0;

				for (u32 k = 0; k < p.intra_refresh; k++) {
					u32 first, end, next;

					ave_refresh_rows(&p, k, &first, &end);
					next = (k + 1) * rows / p.intra_refresh;
					assert(first == clean && end <= rows);
					assert(end == rows || (end - next) * block >= 64);
					clean = next;
				}
				assert(clean == rows);
			}
		}
}

static void intra_refresh_commands(void)
{
	struct ave_dev dev = { .variant = &test_variant,
			       .layout = &ave_layout_t6050_26b123 };

	assert(ave_intra_refresh_supported(ave_layout_for_crc(AVE_FW_TEXT_CRC_T6050_26B123)));
	/* The same commands, but nobody has checked the map there. */
	assert(!ave_intra_refresh_supported(ave_layout_for_crc(AVE_FW_TEXT_CRC_T6050_26B8125)));
	assert(!ave_intra_refresh_supported(ave_layout_for_crc(AVE_FW_TEXT_CRC_T8142_26B123)));
	assert(!ave_intra_refresh_supported(&ave_layout_26a428));
	assert(!ave_intra_refresh_supported(&ave_layout_26b123));
	assert(!ave_intra_refresh_supported(&ave_layout_9003_78_0));
	assert(!ave_intra_refresh_supported(&ave_layout_6070_11_1));
	for (unsigned int codec = 1; codec <= 2; codec++)
		for (unsigned int on = 0; on < 2; on++) {
			bool hevc = codec == AVE_CODEC_HEVC;
			struct ave_session session = {};
			struct ave_ctx ctx = { .ave = &dev, .sess = &session };

			params(&session.p, codec, 1280, 720);
			session.p.bframes = false;
			session.p.reorder_off = true;
			session.p.intra_refresh = on ? 20 : 0;
			start(&ctx);
			assert(get_unaligned_le32(wire + 0x3764) ==
			       (on ? 1 : hevc ? 4 : 0));
			assert(wire[hevc ? 0x9df0 : 0x3821] == on);
			assert(wire[hevc ? 0xbf70 : 0x3b0b] == on);
			if (hevc)
				assert(get_unaligned_le32(wire + 0x3734) == (on ? 0 : 0x736));
			for (unsigned int k = 0; k < 40; k++) {
				struct ave_slot *s = &session.slot[k % session.p.slots];
				const __le32 *map = s->block_map.cpu;

				s->busy = false;
				frame(&ctx, k % session.p.slots, k == 35);
				assert(wire[hevc ? 0x1b56 : 0x13ae] == on);
				assert(get_unaligned_le64(wire + (hevc ? 0x6038 : 0x5890)) ==
				       (on ? s->block_map.dma : 0));
				if (!on)
					continue;
				/* Record 0 is block row 0: the first of a sweep. */
				assert((map[0] & 1) ==
				       (k == 1 || k == 21 || k == 36));
				/* The sweep restarts after a key picture. */
				assert(session.refresh_pos ==
				       (k == 35 ? 0 : k > 35 ? k - 35 : k % 20));
			}
			ave_sess_free_bufs(&dev, &session);
		}
}

static void picture_qps(void)
{
	struct ave_dev dev = { .variant = &test_variant,
			       .layout = &ave_layout_t6050_26b123 };

	assert(ave_picture_qp_supported(ave_layout_for_crc(AVE_FW_TEXT_CRC_T6050_26B123)));
	assert(!ave_picture_qp_supported(ave_layout_for_crc(AVE_FW_TEXT_CRC_T6050_26B8125)));
	assert(!ave_picture_qp_supported(ave_layout_for_crc(AVE_FW_TEXT_CRC_T8142_26B123)));
	assert(!ave_picture_qp_supported(&ave_layout_26a428));
	assert(!ave_picture_qp_supported(&ave_layout_26b123));
	assert(!ave_picture_qp_supported(&ave_layout_9003_78_0));
	assert(!ave_picture_qp_supported(&ave_layout_6070_11_1));
	for (unsigned int codec = 1; codec <= 2; codec++)
		for (unsigned int on = 0; on < (codec == AVE_CODEC_HEVC ? 3 : 2); on++) {
			bool hevc = codec == AVE_CODEC_HEVC;
			struct ave_session session = {};
			struct ave_ctx ctx = { .ave = &dev, .sess = &session };

			params(&session.p, codec, 1280, 720);
			session.p.one_pass = on == 2;
			session.p.bframes = false;
			session.p.reorder_off = true;
			session.p.rc_mode = 3;
			session.p.limit_bytes = 0;
			session.p.gop = 10;
			session.p.picture_qp = on;
			start(&ctx);
			assert(get_unaligned_le32(wire + 0x31f8) ==
			       (hevc ? (on == 2 ? 0x42 : 0x40) : on ? 2 : 0));
			/* The pass and weighted prediction only go together. */
			if (hevc)
				assert(wire[0x9e39] == (on != 2));
			for (unsigned int k = 0; k < 40; k++) {
				/* A forced key picture starts a new GOP. */
				bool key = k < 14 ? k % 10 == 0 : k % 10 == 4;

				session.slot[k % session.p.slots].busy = false;
				session.qps.key = k;
				session.qps.inter = 51 - k;
				frame(&ctx, k % session.p.slots, k == 14);
				assert(get_unaligned_le32(wire + (hevc ? 0x1ad8 : 0x1330)) ==
				       (on ? 2 : 0));
				assert(get_unaligned_le32(wire + (hevc ? 0x1ae4 : 0x133c)) ==
				       (on ? (key ? k : 51 - k) : 0));
			}
			ave_sess_free_bufs(&dev, &session);
		}
	/*
	 * The driver and the firmware both count the GOP to know the next key
	 * picture, so they must agree on its length, beyond 2048 as well.
	 */
	for (unsigned int codec = 1; codec <= 2; codec++) {
		struct ave_session session = {};
		struct ave_ctx ctx = { .ave = &dev, .sess = &session };

		params(&session.p, codec, 640, 360);
		session.p.bframes = false;
		session.p.rc_mode = 3;
		session.p.gop = 5000;
		session.p.picture_qp = true;
		start(&ctx);
		session.frames = 2048;
		session.since_key = 2048;
		assert(!ave_next_is_key(&session, false));
		session.since_key = get_unaligned_le32(wire + 0x36e8);
		assert(session.since_key == 5000 && ave_next_is_key(&session, false));
		ave_sess_free_bufs(&dev, &session);
	}
}

/* Which sessions speed over quality changes, and how. */
static void speed_choice(void)
{
	static const struct {
		const struct ave_fw_layout *layout;
		u32 codec, width, height, refresh, rc_mode;
		bool speed, one_pass;
	} cases[] = {
		{ &ave_layout_t6050_26b123, 2, 1920, 1080, 0, AVE_RC_VBR, true, false },
		{ &ave_layout_t6050_26b123, 2, 1920, 1080, 0, AVE_RC_CQ, true, true },
		{ &ave_layout_t6050_26b123, 2, 1280, 720, 0, AVE_RC_VBR, false, false },
		{ &ave_layout_t6050_26b123, 2, 1280, 720, 0, AVE_RC_CQ, false, true },
		/* A block map in the fast mode hangs the encoder. */
		{ &ave_layout_t6050_26b123, 2, 1920, 1080, 30, AVE_RC_CBR, false, false },
		{ &ave_layout_t6050_26b123, 2, 3840, 2160, 30, AVE_RC_CQ, false, true },
		{ &ave_layout_t6050_26b123, 1, 1920, 1080, 0, AVE_RC_CQ, false, false },
		/* The same commands, but nobody has measured these. */
		{ &ave_layout_26b8125, 2, 1920, 1080, 0, AVE_RC_CQ, false, false },
		{ &ave_layout_26b123, 2, 1920, 1080, 0, AVE_RC_CQ, false, false },
		{ &ave_layout_9003_78_0, 2, 1920, 1080, 0, AVE_RC_CQ, true, false },
	};

	for (unsigned int i = 0; i < ARRAY_SIZE(cases); i++) {
		struct ave_params p = {
			.codec = cases[i].codec, .width = cases[i].width,
			.height = cases[i].height, .intra_refresh = cases[i].refresh,
			.rc_mode = cases[i].rc_mode,
		};

		ave_sess_speed(cases[i].layout, &p);
		assert(p.speed == cases[i].speed && p.one_pass == cases[i].one_pass);
	}
}

/* What decoders need to know: reorder depth and colour. */
static void stream_headers(void)
{
	static const struct ave_fw_layout *const layouts[] = {
		&ave_layout_26a428, &ave_layout_26b123, &ave_layout_t6050_26b123,
	};

	for (unsigned int i = 0; i < 4 * ARRAY_SIZE(layouts); i++) {
		struct ave_dev dev = { .variant = &test_variant,
				       .layout = layouts[i / 4] };
		bool bframes = i & 1, color = i & 2;
		struct ave_session session = {};
		struct ave_ctx ctx = { .ave = &dev, .sess = &session };

		params(&session.p, AVE_CODEC_H264, 1920, 1080);
		session.p.bframes = bframes;
		session.p.refs = bframes ? 5 : 2;
		session.p.vui_color = color;
		session.p.vui_full_range = 1;
		session.p.vui_primaries = 1;
		session.p.vui_transfer = 13;
		session.p.vui_matrix = 6;
		start(&ctx);
		/* The SPS and the firmware's copy of it */
		for (unsigned int copy = 0; copy < 2; copy++) {
			const u8 *vui = wire + (copy ? 0x3ad0 : 0x37d8);

			assert(wire[copy ? 0x3ab1 : 0x37cd] == (bframes ? 0 : 2));
			assert(vui[0x00] == 1 && vui[0x03] == color);
			assert(get_unaligned_le32(vui + 0x04) == 5);
			assert(vui[0x08] == color && vui[0x09] == 1);
			assert(get_unaligned_le16(vui + 0x0a) == (color ? 1 : 2));
			assert(get_unaligned_le16(vui + 0x0c) == (color ? 13 : 2));
			assert(get_unaligned_le16(vui + 0x0e) == (color ? 6 : 2));
			assert(vui[0x20] == 1 && vui[0x21] == 1);
			assert(vui[0x26] == (bframes ? 2 : 0));
			assert(vui[0x27] == (bframes ? 4 : 1));
		}
		ave_sess_free_bufs(&dev, &session);
	}
}

/* The tier goes into the VPS and the SPS. */
static void high_tier(void)
{
	static const struct ave_fw_layout *const layouts[] = {
		&ave_layout_26a428, &ave_layout_26b123, &ave_layout_t6050_26b123,
	};

	for (unsigned int i = 0; i < 2 * ARRAY_SIZE(layouts); i++) {
		struct ave_dev dev = { .variant = &test_variant,
				       .layout = layouts[i / 2] };
		struct ave_session session = {};
		struct ave_ctx ctx = { .ave = &dev, .sess = &session };

		params(&session.p, AVE_CODEC_HEVC, 1920, 1080);
		session.p.high_tier = i & 1;
		start(&ctx);
		assert(get_unaligned_le32(wire + 0x3a34) == 1U + (i & 1));
		assert(get_unaligned_le32(wire + 0x6504) == 1U + (i & 1));
		ave_sess_free_bufs(&dev, &session);
	}
}

static void facts(void)
{
	struct ave_dev dev = { .variant = &test_variant,
			       .layout = &ave_layout_26a428 };
	struct ave_session session = {};
	struct ave_ctx ctx = { .ave = &dev, .sess = &session };
	u8 reply[0x50] = {};

	assert(!ave_layout_for_crc(0));
	assert(!ave_layout_for_crc(0xffffffff));
	assert(!ave_layout_for_crc(0x2ce7359e));
	assert(ave_layout_for_crc(0x69c54454) == &ave_layout_9003_78_0);
	/* The A18 Pro's 27.2 build takes the 26B123 command sizes. */
	assert(ave_layout_for_crc(AVE_FW_TEXT_CRC_T8140_26B123) == &ave_layout_26b123);
	assert(ave_layout_26b123.bytes[0][AVE_IMAGE_PROCESS] == 0x6e08);
	assert(ave_layout_26b123.bytes[1][AVE_IMAGE_PROCESS] == 0x78c8);
	assert(ave_fw_check_build(&dev) == -EOPNOTSUPP);

	assert(ave_layout_for_crc(AVE_FW_TEXT_CRC_T6020_6070) == &ave_layout_6070_11_1);
	assert(!ave_layout_for_crc(AVE_FW_TEXT_CRC_T6020_6070 ^ 1));
	/* Admit the normalized H14C identity, never the J414c loader CRC. */
	assert(ave_layout_for_crc(AVE_FW_TEXT_CRC_T6021_6070) == &ave_layout_6070_11_1);
	assert(!ave_layout_for_crc(0x6fbc7f77));

	/* The M1 Max image runs the M1 Pro's 6070.11.1 command layout. */
	dev.text_crc = AVE_FW_TEXT_CRC_T6001_6070;
	dev.layout = ave_layout_for_crc(dev.text_crc);
	assert(dev.layout == &ave_layout_6070_11_1);
	assert(ave_fw_check_build(&dev) == 0);
	/* The M1 (T8103) 22G74 image runs the 6070.11.1 command layout. */
	dev.text_crc = AVE_FW_TEXT_CRC_T8103_22G74;
	dev.layout = ave_layout_for_crc(dev.text_crc);
	assert(dev.layout == &ave_layout_6070_11_1);
	assert(ave_layout_6070_11_1.max_sessions == AVE_MAX_SESSIONS);
	assert(ave_fw_check_build(&dev) == 0);
	assert(!ave_layout_for_crc(AVE_FW_TEXT_CRC_T8103_22G74 ^ 1));
	for (unsigned int codec = 1; codec <= 2; codec++) {
		params(&session.p, codec, 1920, 1080);
		assert(ave_sess_alloc(&dev, &session) == 0);
		for (unsigned int i = 0; i < AVE_6070_LOWRES_RESULTS; i++)
			assert(session.ref_d[i].dma);
		ave_sess_free_bufs(&dev, &session);
		memset(&session, 0, sizeof(session));
	}
	dev.text_crc = 0x460c7a7c;
	dev.layout = ave_layout_for_crc(dev.text_crc);
	assert(ave_fw_check_build(&dev) == 0);

	dev.text_crc = 0x69c54454;
	assert(ave_fw_check_build(&dev) == -EOPNOTSUPP);
	dev.layout = ave_layout_for_crc(dev.text_crc);
	assert(ave_fw_check_build(&dev) == 0);
	struct ave_variant probe_only = test_variant;

	probe_only.boot_qualified = false;
	probe_only.regs = NULL;
	dev.variant = &probe_only;
	assert(ave_fw_check_build(&dev) == -EOPNOTSUPP);
	dev.variant = &ave_t6031;
	dev.text_crc = AVE_FW_TEXT_CRC_T6031_26B123;
	dev.layout = ave_layout_for_crc(dev.text_crc);
	assert(ave_fw_check_boot(&dev) == 0);
	assert(ave_fw_check_build(&dev) == 0);
	dev.variant = &ave_t6031_probe_only;
	assert(ave_fw_check_boot(&dev) == -EOPNOTSUPP);
	assert(ave_fw_check_build(&dev) == -EOPNOTSUPP);
	dev.variant = &ave_t6031;
	dev.text_crc ^= 1U;
	assert(ave_fw_check_boot(&dev) == -EOPNOTSUPP);
	dev.variant = &test_variant;
	dev.text_crc = 0x87279429;
	dev.layout = &ave_layout_26a428;

	for (unsigned int codec = 1; codec <= 2; codec++) {
		params(&session.p, codec, 1920, 1080);
		start(&ctx);
		assert(wire_len == (codec == 1 ? 0x3b40U : 0x13ee0U));
		assert(get_unaligned_le32(wire + 0x50) == 0xec000);
		assert(get_unaligned_le32(wire + 0x94) == 5);
		assert(get_unaligned_le32(wire + 0x918) == 5);
		assert(get_unaligned_le32(wire + 0xb00) == 5);
		assert(get_unaligned_le32(wire + 0xb10) == 0x10000);
		assert(get_unaligned_le32(wire + 0xdbc) == 5);
		assert(get_unaligned_le32(wire + 0xfe4) == 5);
		assert(get_unaligned_le32(wire + 0xc0) == 1920 * 1120 / 2);
		assert(get_unaligned_le32(wire + 0xd0) == 2048 * 2048 / 128);
		assert(get_unaligned_le32(wire + 0x322c) == 1920);
		assert(get_unaligned_le32(wire + 0x3230) == 1088);
		assert(get_unaligned_le32(wire + 0x3618) == 4000000);
		assert(get_unaligned_le64(wire + 0x3638) ==
		       0x415e848000000000ULL); /* 8e6 */
		if (codec == 1) {
			assert(get_unaligned_le32(wire + 0x37d0) ==
			       (120U << 16 | 4));
			assert(wire[0x37d4] == 68 && wire[0x37d6] == 1);
			assert(get_unaligned_le32(wire + 0x3a98) == 77);
			assert(get_unaligned_le32(wire + 0x3aa0) == 40);
			assert(get_unaligned_le32(wire + 0x3ac0) ==
			       (67U << 16 | 119));
			assert(wire[0x3ac7] == 1);
			assert(get_unaligned_le32(wire + 0x3acc) >> 16 == 4);
		} else {
			assert(get_unaligned_le32(wire + 0x68) == 2);
			assert(get_unaligned_le32(wire + 0x66b8) == 1920);
			assert(get_unaligned_le32(wire + 0x66bc) == 1088);
			assert(get_unaligned_le32(wire + 0x6708) == 2);
		}
		session.frames = 0;
		frame(&ctx, 0, false);
		assert(wire_len == (codec == 1 ? 0x6df8U : 0x78b8U));
		assert(get_unaligned_le32(wire + 0x20) == 0x13);
		assert(get_unaligned_le64(wire + 0x30) == 46400000);
		assert(get_unaligned_le32(wire +
					  (codec == 1 ? 0xdc0 : 0x1568)) == 1);
		assert(get_unaligned_le32(wire +
					  (codec == 1 ? 0x58b8 : 0x6060)) ==
		       0x10000);
		assert(get_unaligned_le32(wire +
					  (codec == 1 ? 0x58c8 : 0x6070)) ==
		       0x4000);
		if (codec == 1)
			assert(get_unaligned_le32(wire + 0x58e0) == 0x360000);
		frame(&ctx, 4, false);
		assert(get_unaligned_le32(wire + 0x20) == 0x17);
		assert(get_unaligned_le32(wire +
					  (codec == 1 ? 0xdc0 : 0x1568)) == 0);
		assert(get_unaligned_le64(wire +
					  (codec == 1 ? 0x5760 : 0x5f08)) ==
		       480000);
		unsigned int before = submissions;

		assert(ave_cmd_process(&ctx, session.p.slots, NULL, 0, 0,
				       session.p.bitrate, false, false) == -EINVAL);

		assert(ave_cmd_process(&ctx, 0, NULL, 0, 0, session.p.bitrate,
				       true, false) == -EOPNOTSUPP);
		assert(ave_cmd_process(&ctx, 0, NULL, 0, 0, 12000000, false, false) ==
		       -EOPNOTSUPP);
		assert(submissions == before);
		dev.sessions[0] = &ctx;
		put_unaligned_le64(session.client, reply + 0x10);
		put_unaligned_le32(0x17, reply + 0x20);
		struct ave_reply decoded;

		assert(dev.layout->abi->parse_reply(dev.layout->abi, reply,
						    sizeof(reply),
						    &decoded) == 0);
		ave_sess_reply(&dev, &decoded);
		assert(!session.slot[4].busy && session.slot[4].done);
		assert(!session.slot[4].dma_faulted);
		assert(ctx.ready == (int)codec);
		if (codec == 1) {
			struct apple_ave_dma_faults dma_faults = { .count = 7 };

			dev.dma_faults = &dma_faults;
			session.slot[4].done = false;
			session.done_count = 0;
			session.done_head = 0;
			session.slot[4].busy = true;
			session.busy = 1;
			session.slot[4].dma_faults = apple_ave_dma_fault_count(dev.dma_faults);
			session.slot[4].dma_faulted = false;
			dma_faults.count++;
			ave_sess_reply(&dev, &decoded);
			assert(session.slot[4].done && session.slot[4].dma_faulted);
			ctx.ready--;
			dev.dma_faults = NULL;
		}
		dev.sessions[0] = NULL;
		ave_sess_free_bufs(&dev, &session);
		memset(&session, 0, sizeof(session));
	}
	dev.layout = &ave_layout_26b123;
	for (unsigned int codec = 1; codec <= 2; codec++) {
		u32 d = codec == 1 ? 0 : 0x7a8;
		struct vb2_v4l2_buffer src = {};

		params(&session.p, codec, 1280, 720);
		session.p.bframes = false;
		session.p.reorder_off = true;
		session.p.refs = 2;
		session.p.slots = 3;
		session.p.bitrate = 8000000;
		session.p.limit_bytes = 2000000;
		start(&ctx);
		frame(&ctx, 0, true);
		assert(wire_len == (codec == 1 ? 0x6e08U : 0x78c8U));
		assert(get_unaligned_le32(wire + 0x1338 + d) == 8000000U);
		assert(get_unaligned_le32(wire + 0x1340 + d) == 1U);
		assert(get_unaligned_le64(wire + 0x1348 + d) == 0x416e848000000000ULL);
		assert(get_unaligned_le64(wire + 0x1350 + d) == 0x3ff0000000000000ULL);
		assert(get_unaligned_le32(wire + 0x1370 + d) == 1U);
		assert(get_unaligned_le32(wire + 0x29d8 + d) == 2U);
		assert(get_unaligned_le32(wire + 0x29dc + d) == 0xffffffffU);
		assert(ave_cmd_process(&ctx, 1, &src, 0x8f0000000ULL, 0,
				       2000000U, false, false) == 0);
		assert(session.slot[1].src == &src);
		assert(session.slot[1].bitrate == 2000000U);
		assert(get_unaligned_le32(wire + 0x1338 + d) == 2000000U);
		assert(get_unaligned_le32(wire + 0x1340 + d) == 1U);
		assert(get_unaligned_le64(wire + 0x1348 + d) == 0x414e848000000000ULL);
		assert(get_unaligned_le32(wire + 0x1370 + d) == 0U);
		assert(get_unaligned_le32(wire + 0x29d8 + d) == 0U);
		assert(get_unaligned_le32(wire + 0x29dc + d) == 0xffffffffU);
		ave_sess_free_bufs(&dev, &session);
		memset(&session, 0, sizeof(session));
	}
	dev.layout = &ave_layout_26a428;
	for (unsigned int codec = 1; codec <= 2; codec++) {
		params(&session.p, codec, 1920, 1080);
		session.p.rc_mode = 3;
		session.p.slots = 7;
		session.p.initial_qp = 28;
		session.p.max_qp = 48;
		session.p.bitrate = codec == 1 ? 14100000 : 7050000;
		session.p.limit_bytes = 0;
		session.p.coded_cap = 0x458000;
		start(&ctx);
		assert(get_unaligned_le32(wire + 0x918) == 7);
		assert(get_unaligned_le32(wire + 0xb00) == 7);
		assert(get_unaligned_le32(wire + 0x1868) == 3);
		assert(get_unaligned_le32(wire + 0x1888) == 0xa4000);
		assert(get_unaligned_le32(wire + 0x1898) == 0xa4000);
		assert(get_unaligned_le32(wire + 0x988) == 0x458000);
		assert(get_unaligned_le32(wire + 0x3620) == 28);
		assert(get_unaligned_le32(wire + 0x3734) == 0);
		assert(get_unaligned_le32(wire + 0x36d0) ==
		       (codec == 1 ? 0x10600U : 0x10700U));
		if (codec == 1) {
			assert(wire[0x3830] == 0);
		} else {
			assert(get_unaligned_le32(wire + 0x3708) == 1);
			assert(get_unaligned_le32(wire + 0x37c8) == 1);
			assert(get_unaligned_le32(wire + 0x9e38) == 0x100);
		}
		frame(&ctx, 6, false);
		assert(get_unaligned_le32(wire + 0x20) == 0x19);
		if (codec == 1) {
			assert(get_unaligned_le64(wire + 0x58d8) == 0);
			assert(get_unaligned_le32(wire + 0x58e0) == 0);
		}
		ave_sess_free_bufs(&dev, &session);
		memset(&session, 0, sizeof(session));
	}
	params(&session.p, 2, 1920, 1080);
	session.p.bit_depth = 10;
	session.p.profile = 2;
	session.p.min_qp = -12;
	session.p.stride *= 2;
	session.p.coded_cap = session.p.coded_cap * 5 / 4;
	start(&ctx);
	assert(get_unaligned_le32(wire + 0xa0) == 0x290400);
	assert(get_unaligned_le32(wire + 0xc0) == 0x148200);
	assert(get_unaligned_le32(wire + 0x1bc0) == 0x47b800);
	assert(get_unaligned_le32(wire + 0x35e8) == 0x10040);
	assert(get_unaligned_le32(wire + 0x3a60) == 0x01000101);
	assert(get_unaligned_le32(wire + 0x6530) == 0x01000000);
	assert(get_unaligned_le32(wire + 0x66dc) == 2);
	ave_sess_free_bufs(&dev, &session);
	memset(&session, 0, sizeof(session));

	params(&session.p, 1, 1366, 768);
	session.p.profile = 6;
	session.p.high = true;
	start(&ctx);
	assert(get_unaligned_le32(wire + 0x3a98) == 100);
	assert(wire[0x3b0d] == 1 && wire[0x3823] == 1 && wire[0x3820] == 1);
	assert(get_unaligned_le32(wire + 0x3ac8) >> 16 == 5);
	ave_sess_free_bufs(&dev, &session);
	params(&session.p, 1, 1920, 1080);
	session.p.bframes = false;
	session.p.profile = 2;
	session.p.refs = 2;
	session.p.slots = 3;
	start(&ctx);
	frame(&ctx, 2, false);
	assert(get_unaligned_le32(wire + 0x20) == 0x15);
	assert(get_unaligned_le32(wire + 0x2c) == 0x140);
	ave_sess_free_bufs(&dev, &session);

	/* Portrait sizes: 1080x1920 (right-cropped) and 2160x3840 (4K vertical). */
	static const u32 portrait[][2] = { { 1080, 1920 }, { 2160, 3840 } };

	for (unsigned int i = 0; i < ARRAY_SIZE(portrait); i++) {
		u32 w = portrait[i][0], h = portrait[i][1];
		u32 cw = ALIGN(w, 16), ch = ALIGN(h, 16);

		for (unsigned int c = 1; c <= 2; c++) {
			const struct ave_start_layout *sl =
				&dev.layout->start[c - 1];

			params(&session.p, c, w, h);
			if (c == 2 && w == 2160) {
				session.p.bit_depth = 10;
				session.p.profile = 2;
				session.p.min_qp = -12;
				session.p.stride *= 2;
				session.p.coded_cap = session.p.coded_cap * 5 / 4;
			}
			start(&ctx);
			assert(get_unaligned_le32(wire + sl->coded_w) == cw);
			assert(get_unaligned_le32(wire + sl->coded_h) == ch);
			if (c == 1) {
				assert(wire[sl->h264_crop] == (cw != w));
				assert(get_unaligned_le32(wire +
							  sl->h264_crop_right) ==
				       (cw - w) / 2);
				assert(get_unaligned_le32(wire +
							  sl->h264_crop_bottom) ==
				       (ch - h) / 2);
			} else {
				assert(get_unaligned_le32(wire + sl->hevc_conf) ==
				       (cw != w || ch != h));
				assert(get_unaligned_le32(wire +
							  sl->hevc_conf_right) ==
				       (cw - w) / 2);
			}
			frame(&ctx, 0, false);
			ave_sess_free_bufs(&dev, &session);
			memset(&session, 0, sizeof(session));
		}
	}

	/* 2304x4096 H.264 hits p->ch / 16 == 256; mb_height must be written as 16-bit LE. */
	{
		const struct ave_start_layout *sl = &dev.layout->start[0];

		params(&session.p, 1, 2304, 4096);
		start(&ctx);
		assert(session.ref_b[0].size == 0x100000);
		assert(session.ref_b[0].alloc == 0x140000);
		assert(session.ref_f[0].size == 0x40000);
		assert(get_unaligned_le32(wire + sl->coded_w) == 2304);
		assert(get_unaligned_le32(wire + sl->coded_h) == 4096);
		assert(get_unaligned_le16(wire + sl->mb_height) == 256);
		assert(wire[sl->mb_height + 2] == 1 && wire[sl->mb_height + 3] == 1);
		assert(get_unaligned_le32(wire + sl->mb_size) == ((255U << 16) | 143U));
		frame(&ctx, 0, false);
		ave_sess_free_bufs(&dev, &session);
		memset(&session, 0, sizeof(session));
	}

	assert(alloc_count == free_count);
	puts("ok: CRC/boot gates, T6040/CQ/Main10, bounds, replies, refusal, allocations");
}
#endif

int main(int argc, char **argv)
{
	struct ave_dev dev = {
		.variant = &test_variant,
#ifdef TEST_LAYOUT
		.layout = &ave_layout_9003_78_0,
#endif
	};
	struct ave_session session = {};
	struct ave_ctx ctx = { .ave = &dev, .sess = &session };

	if (argc > 1 && !strcmp(argv[1], "--matrix")) {
		/* Byte-for-byte regression input, including addresses and headers. */
		static const u32 geometry[][2] = {
			{ 320, 240 },	{ 1280, 720 },	{ 1366, 768 },
			{ 1920, 1080 }, { 2408, 1506 }, { 3840, 2160 },
		};
		static const u32 rates[] = { 1000000, 4000000, 12000000 };

		for (unsigned int i = 0; i < 288; i++) {
			u32 codec = i < 216 ? 1 : 2;
			u32 n = codec == 1 ? i : i - 216;
			u32 mode = n % 2 ? 4 : 2;

			n /= 2;
			u32 rate = rates[n % 3];

			n /= 3;
			u32 b = n % 2;

			n /= 2;
			u32 profile = codec == 1 ? 2 + 2 * (n % 3) : 1;

			if (codec == 1)
				n /= 3;
			params(&session.p, codec, geometry[n][0],
			       geometry[n][1]);
			session.p.profile = profile;
			session.p.high = codec == 1 && profile == 6;
			session.p.bframes = b;
			session.p.refs = b ? 5 : 2;
			session.p.slots = b ? 5 : 3;
			session.p.reorder_off = !b;
			session.p.bitrate = rate;
			session.p.rc_mode = mode;
			session.p.limit_bytes = mode == 4 ? rate / 4 : 0;
			start(&ctx);
			assert(fwrite(wire, 1, wire_len, stdout) == wire_len);
			for (unsigned int slot = 0; slot < session.p.slots;
			     slot++) {
				frame(&ctx, slot, slot == 1);
				assert(fwrite(wire, 1, wire_len, stdout) ==
				       wire_len);
			}
			ave_sess_free_bufs(&dev, &session);
			memset(&session, 0, sizeof(session));
		}
		return 0;
	}

	if (argc > 1 && !strcmp(argv[1], "--case")) {
		/* An optional synthetic case for offline, private capture comparison. */
		assert(argc == 20);
#ifndef TEST_BASELINE
		if (atoi(argv[2]))
			dev.layout = &ave_layout_26a428;
#endif
		params(&session.p, atoi(argv[3]), atoi(argv[4]), atoi(argv[5]));
		session.p.profile = atoi(argv[6]);
		session.p.high = session.p.profile == 6;
		session.p.level = atoi(argv[7]);
		session.p.bitrate = atoi(argv[8]);
		session.p.rc_mode = atoi(argv[9]);
		session.p.bframes = atoi(argv[10]);
		session.p.refs = atoi(argv[11]);
		session.p.slots = atoi(argv[12]);
		session.p.gop = atoi(argv[13]);
		session.p.fps_int = atoi(argv[14]);
		session.p.fps_num = session.p.fps_int;
		session.p.stride = atoi(argv[15]);
		session.p.reorder_off = atoi(argv[16]);
		session.p.intra_only = session.p.gop == 1 &&
				       session.p.codec == 1;
		session.p.limit_bytes =
			session.p.rc_mode == 4 ? session.p.bitrate / 4 : 0;
#ifndef TEST_BASELINE
		session.p.initial_qp = atoi(argv[17]);
		session.p.bit_depth = atoi(argv[18]);
		if (session.p.bit_depth == 10)
			session.p.min_qp = -12;
		if (session.p.bit_depth == 10)
			session.p.coded_cap = session.p.coded_cap * 5 / 4;
		if (session.p.rc_mode == 3) {
			session.p.max_qp = 48;
			session.p.coded_cap =
				session.p.initial_qp == 40 ? 0x3a4000 :
				session.p.initial_qp == 28 ? 0x458000 :
							     0x5fc000;
		}
#endif
		start(&ctx);
		if (atoi(argv[19])) {
			session.frames = 0;
			frame(&ctx, 0, false);
		}
		assert(fwrite(wire, 1, wire_len, stdout) == wire_len);
		return 0;
	}
#ifndef TEST_BASELINE
	check_idr_interval(&ave_layout_26b123, AVE_CODEC_HEVC, false, 2047, 2047);
	check_idr_interval(&ave_layout_26b123, AVE_CODEC_HEVC, false, 2048, 2048);
	check_idr_interval(&ave_layout_26b123, AVE_CODEC_HEVC, false, 2049, 2048);
	check_idr_interval(&ave_layout_26a428, AVE_CODEC_HEVC, false, 65535, 2048);
	check_idr_interval(&ave_layout_26b123, AVE_CODEC_H264, false, 65535, 65535);
	hevc_reference_set();
	check_idr_interval(&ave_layout_26b123, AVE_CODEC_HEVC, true, 65535, 65535);
	check_idr_interval(&ave_layout_9003_78_0, AVE_CODEC_HEVC, false, 65535, 65535);
	t6050_avc_metadata(1152, 640, 65536);
	t6050_avc_metadata(1920, 1080, 131072);
	t6050_avc_metadata(1152, 2048, 262144);
	stopped_memory();
	block_maps();
	intra_refresh_commands();
	picture_qps();
	speed_choice();
	stream_headers();
	high_tier();
	facts();
#else
	(void)test_regs;
#endif
	/* Exercise alignment, profile/GOP/rate combinations under sanitizers. */
	static const u32 sizes[][2] = {
		{ 320, 240 },	{ 640, 480 },	{ 1280, 720 },	{ 1366, 768 },
		{ 1920, 1080 }, { 2408, 1506 }, { 3840, 2160 },
	};
	for (unsigned int c = 1; c <= 2; c++)
		for (unsigned int i = 0; i < ARRAY_SIZE(sizes); i++) {
			params(&session.p, c, sizes[i][0], sizes[i][1]);
			start(&ctx);
			for (unsigned int s = 0; s < session.p.slots; s++)
				frame(&ctx, s, true);
			ave_sess_free_bufs(&dev, &session);
			memset(&session, 0, sizeof(session));
		}
	/* Portrait sizes: 1080x1920 (right-cropped) and 2160x3840 (4K vertical). */
	static const u32 portrait[][2] = { { 1080, 1920 }, { 2160, 3840 } };

	for (unsigned int i = 0; i < ARRAY_SIZE(portrait); i++) {
		u32 w = portrait[i][0], h = portrait[i][1];
		u32 cw = ALIGN(w, 16), ch = ALIGN(h, 16);

		for (unsigned int c = 1; c <= 2; c++) {
			const struct ave_start_layout *sl =
				&dev.layout->start[c - 1];

			params(&session.p, c, w, h);
			if (c == 2 && w == 2160) {
				session.p.bit_depth = 10;
				session.p.profile = 2;
				session.p.min_qp = -12;
				session.p.stride *= 2;
				session.p.coded_cap = session.p.coded_cap * 5 / 4;
			}
			start(&ctx);
			assert(get_unaligned_le32(wire + sl->coded_w) == cw);
			assert(get_unaligned_le32(wire + sl->coded_h) == ch);
			if (c == 1) {
				assert(wire[sl->h264_crop] == (cw != w));
				assert(get_unaligned_le32(wire +
							  sl->h264_crop_right) ==
				       (cw - w) / 2);
				assert(get_unaligned_le32(wire +
							  sl->h264_crop_bottom) ==
				       (ch - h) / 2);
			} else {
				assert(get_unaligned_le32(wire + sl->hevc_conf) ==
				       (cw != w || ch != h));
				assert(get_unaligned_le32(wire +
							  sl->hevc_conf_right) ==
				       (cw - w) / 2);
			}
			frame(&ctx, 0, false);
			ave_sess_free_bufs(&dev, &session);
			memset(&session, 0, sizeof(session));
		}
	}

	/* 2304x4096 H.264 runs cleanly on 9003 too (doesn't touch counted mb_height). */
	assert(alloc_count == free_count);
	puts("ok: J700 builder and allocation alignment matrix");
	return 0;
}
