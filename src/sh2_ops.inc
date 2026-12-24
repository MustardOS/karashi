OP(00): goto SLOW;
OP(02):
	if (m == 0) r[n] = cpu->sr | t;
	else if (m == 1) r[n] = cpu->gbr;
	else if (m == 2) r[n] = cpu->vbr;
	else goto SLOW;
	NEXT(1);
OP(04): WRITE8(r[0] + r[n], r[m]); NEXT(1);
OP(05): WRITE16(r[0] + r[n], r[m]); NEXT(1);
OP(06): WRITE32(r[0] + r[n], r[m]); NEXT(1);
OP(07): cpu->macl = r[n] * r[m]; NEXT(2);
OP(08):
	if (opcode == 0x0008) t = 0;
	else if (opcode == 0x0018) t = 1;
	else if (opcode == 0x0028) cpu->mach = cpu->macl = 0;
	else goto SLOW;
	NEXT(1);
OP(09):
	if (opcode != 0x0009) {
		if (m == 2) r[n] = t;
		else if (opcode == 0x0019) {
			cpu->sr &= ~(uint32_t) (SH2_M | SH2_Q);
			t = 0;
		} else goto SLOW;
	}
	NEXT(1);
OP(0a):
	if (m == 0) r[n] = cpu->mach;
	else if (m == 1) r[n] = cpu->macl;
	else if (m == 2) r[n] = cpu->pr;
	else goto SLOW;
	NEXT(1);
OP(0c): READ8(value, r[0] + r[m]); r[n] = (uint32_t) (int32_t) (int8_t) value; NEXT(1);
OP(0d): READ16(value, r[0] + r[m]); r[n] = (uint32_t) (int32_t) (int16_t) value; NEXT(1);
OP(0e): READ32(value, r[0] + r[m]); r[n] = value; NEXT(1);
OP(0f): {
	uint32_t right;
	uint64_t sum;
	if (cpu->sr & SH2_S) goto SLOW;
	READ32(value, r[n]);
	READ32(right, r[m] + (n == m ? 4 : 0));
	r[n] += 4;
	r[m] += 4;
	sum = ((uint64_t) cpu->mach << 32 | cpu->macl) + (uint64_t) ((int64_t) (int32_t) value * (int32_t) right);
	cpu->mach = (uint32_t) (sum >> 32);
	cpu->macl = (uint32_t) sum;
	NEXT(3);
}
OP(10): WRITE32(r[n] + (opcode & 15) * 4, r[m]); NEXT(1);
OP(20): WRITE8(r[n], r[m]); NEXT(1);
OP(21): WRITE16(r[n], r[m]); NEXT(1);
OP(22): WRITE32(r[n], r[m]); NEXT(1);
OP(24): WRITE8(r[n] - 1, r[m]); r[n] -= 1; NEXT(1);
OP(25): WRITE16(r[n] - 2, r[m]); r[n] -= 2; NEXT(1);
OP(26): WRITE32(r[n] - 4, r[m]); r[n] -= 4; NEXT(1);
OP(27):
	cpu->sr = (cpu->sr & ~(uint32_t) (SH2_Q | SH2_M)) | (r[n] >> 31) << 8 | (r[m] >> 31) << 9;
	t = (r[n] ^ r[m]) >> 31;
	NEXT(1);
OP(28): t = !(r[n] & r[m]); NEXT(1);
OP(29): r[n] &= r[m]; NEXT(1);
OP(2a): r[n] ^= r[m]; NEXT(1);
OP(2b): r[n] |= r[m]; NEXT(1);
OP(2c):
	value = r[n] ^ r[m];
	t = !(value & 0xff) || !(value & 0xff00) || !(value & 0xff0000) || !(value & 0xff000000);
	NEXT(1);
OP(2d): r[n] = r[n] >> 16 | r[m] << 16; NEXT(1);
OP(2e): cpu->macl = (r[n] & 0xffff) * (r[m] & 0xffff); NEXT(2);
OP(2f): cpu->macl = (uint32_t) ((int32_t) (int16_t) r[n] * (int32_t) (int16_t) r[m]); NEXT(2);
OP(30): t = r[n] == r[m]; NEXT(1);
OP(32): t = r[n] >= r[m]; NEXT(1);
OP(33): t = (int32_t) r[n] >= (int32_t) r[m]; NEXT(1);
OP(34): {
	uint32_t old = cpu->sr >> 8 & 1;
	uint32_t negative = cpu->sr >> 9 & 1;
	uint32_t shifted = r[n] << 1 | t;
	uint32_t carry;
	uint32_t top = r[n] >> 31;
	r[n] = shifted;
	value = r[m];
	if (old == negative) {
		r[n] = shifted - value;
		carry = r[n] > shifted;
	} else {
		r[n] = shifted + value;
		carry = r[n] < shifted;
	}
	carry ^= top;
	t = carry ^ 1;
	cpu->sr = (cpu->sr & ~(uint32_t) SH2_Q) | (carry ^ negative) << 8;
	NEXT(1);
}
OP(35): {
	uint64_t product = (uint64_t) r[n] * r[m];
	cpu->mach = (uint32_t) (product >> 32);
	cpu->macl = (uint32_t) product;
	NEXT(2);
}
OP(36): t = r[n] > r[m]; NEXT(1);
OP(37): t = (int32_t) r[n] > (int32_t) r[m]; NEXT(1);
OP(38): r[n] -= r[m]; NEXT(1);
OP(3a): {
	uint64_t taken = (uint64_t) r[m] + t;
	t = taken > r[n];
	r[n] -= (uint32_t) taken;
	NEXT(1);
}
OP(3b):
	value = r[n] - r[m];
	t = ((r[n] ^ r[m]) & (r[n] ^ value)) >> 31;
	r[n] = value;
	NEXT(1);
OP(3c): r[n] += r[m]; NEXT(1);
OP(3d): {
	int64_t product = (int64_t) (int32_t) r[n] * (int32_t) r[m];
	cpu->mach = (uint32_t) ((uint64_t) product >> 32);
	cpu->macl = (uint32_t) product;
	NEXT(2);
}
OP(3e): {
	uint64_t sum = (uint64_t) r[n] + r[m] + t;
	t = (uint32_t) (sum >> 32);
	r[n] = (uint32_t) sum;
	NEXT(1);
}
OP(3f):
	value = r[n] + r[m];
	t = (~(r[n] ^ r[m]) & (r[n] ^ value)) >> 31;
	r[n] = value;
	NEXT(1);
OP(40):
	switch (opcode & 0xff) {
		case 0x00:
		case 0x04:
		case 0x20:
		case 0x24:
			value = r[n];
			r[n] = value << 1 | ((opcode & 0xff) == 0x04 ? value >> 31 : (opcode & 0xff) == 0x24 ? t : 0);
			t = value >> 31;
			break;
		case 0x01: t = r[n] & 1; r[n] >>= 1; break;
		case 0x05: value = r[n]; t = value & 1; r[n] = value >> 1 | value << 31; break;
		case 0x21: t = r[n] & 1; r[n] = (uint32_t) ((int32_t) r[n] >> 1); break;
		case 0x25: value = r[n]; r[n] = value >> 1 | t << 31; t = value & 1; break;
		case 0x02: WRITE32(r[n] - 4, cpu->mach); r[n] -= 4; break;
		case 0x12: WRITE32(r[n] - 4, cpu->macl); r[n] -= 4; break;
		case 0x22: WRITE32(r[n] - 4, cpu->pr); r[n] -= 4; break;
		case 0x06: READ32(value, r[n]); cpu->mach = value; r[n] += 4; break;
		case 0x16: READ32(value, r[n]); cpu->macl = value; r[n] += 4; break;
		case 0x26: READ32(value, r[n]); cpu->pr = value; r[n] += 4; break;
		case 0x08: r[n] <<= 2; break;
		case 0x18: r[n] <<= 8; break;
		case 0x28: r[n] <<= 16; break;
		case 0x09: r[n] >>= 2; break;
		case 0x19: r[n] >>= 8; break;
		case 0x29: r[n] >>= 16; break;
		case 0x0a: cpu->mach = r[n]; break;
		case 0x1a: cpu->macl = r[n]; break;
		case 0x2a: cpu->pr = r[n]; break;
		case 0x1e: cpu->gbr = r[n]; break;
		case 0x2e: cpu->vbr = r[n]; break;
		case 0x10: t = !--r[n]; break;
		case 0x11: t = (int32_t) r[n] >= 0; break;
		case 0x15: t = (int32_t) r[n] > 0; break;
		case 0x0b: BRANCH_CALL(r[n]);
		case 0x2b: BRANCH(r[n]);
		default: goto SLOW;
	}
	NEXT(1);
OP(4f): {
	uint32_t right;
	uint64_t sum;
	if (cpu->sr & SH2_S) goto SLOW;
	READ16(value, r[n]);
	READ16(right, r[m] + (n == m ? 2 : 0));
	r[n] += 2;
	r[m] += 2;
	sum = ((uint64_t) cpu->mach << 32 | cpu->macl) + (uint64_t) ((int64_t) (int16_t) value * (int16_t) right);
	cpu->mach = (uint32_t) (sum >> 32);
	cpu->macl = (uint32_t) sum;
	NEXT(3);
}
OP(50): READ32(value, r[m] + (opcode & 15) * 4); r[n] = value; NEXT(1);
OP(60): READ8(value, r[m]); r[n] = (uint32_t) (int32_t) (int8_t) value; NEXT(1);
OP(61): READ16(value, r[m]); r[n] = (uint32_t) (int32_t) (int16_t) value; NEXT(1);
OP(62): READ32(value, r[m]); r[n] = value; NEXT(1);
OP(63): r[n] = r[m]; NEXT(1);
OP(64): READ8(value, r[m]); r[m] += 1; r[n] = (uint32_t) (int32_t) (int8_t) value; NEXT(1);
OP(65): READ16(value, r[m]); r[m] += 2; r[n] = (uint32_t) (int32_t) (int16_t) value; NEXT(1);
OP(66): READ32(value, r[m]); r[m] += 4; r[n] = value; NEXT(1);
OP(67): r[n] = ~r[m]; NEXT(1);
OP(68): r[n] = (r[m] & 0xffff0000) | (r[m] & 0xff) << 8 | (r[m] >> 8 & 0xff); NEXT(1);
OP(69): r[n] = r[m] << 16 | r[m] >> 16; NEXT(1);
OP(6a): {
	uint64_t taken = (uint64_t) r[m] + t;
	t = taken > 0;
	r[n] = (uint32_t) (0 - taken);
	NEXT(1);
}
OP(6b): r[n] = 0u - r[m]; NEXT(1);
OP(6c): r[n] = r[m] & 0xff; NEXT(1);
OP(6d): r[n] = r[m] & 0xffff; NEXT(1);
OP(6e): r[n] = (uint32_t) (int32_t) (int8_t) r[m]; NEXT(1);
OP(6f): r[n] = (uint32_t) (int32_t) (int16_t) r[m]; NEXT(1);
OP(70): r[n] += (uint32_t) (int32_t) (int8_t) opcode; NEXT(1);
OP(80):
	switch (n) {
		case 0x0: WRITE8(r[m] + (opcode & 15), r[0]); break;
		case 0x1: WRITE16(r[m] + (opcode & 15) * 2, r[0]); break;
		case 0x4: READ8(value, r[m] + (opcode & 15)); r[0] = (uint32_t) (int32_t) (int8_t) value; break;
		case 0x5: READ16(value, r[m] + (opcode & 15) * 2); r[0] = (uint32_t) (int32_t) (int16_t) value; break;
		case 0x8: t = r[0] == (uint32_t) (int32_t) (int8_t) opcode; break;
		case 0x9: if (t) JUMP(pc + 4 + (uint32_t) ((int8_t) opcode * 2)); NOT_TAKEN; break;
		case 0xb: if (!t) JUMP(pc + 4 + (uint32_t) ((int8_t) opcode * 2)); NOT_TAKEN; break;
		case 0xd: if (t) BRANCH(pc + 4 + (uint32_t) ((int8_t) opcode * 2)); NOT_TAKEN; break;
		case 0xf: if (!t) BRANCH(pc + 4 + (uint32_t) ((int8_t) opcode * 2)); NOT_TAKEN; break;
		default: goto SLOW;
	}
	NEXT(1);
OP(90): NEAR_CODE(); READ_CODE16(value, CODE_BASE + (opcode & 0xff) * 2); r[n] = (uint32_t) (int32_t) (int16_t) value; NEXT(1);
OP(c0):
	switch (n) {
		case 0x0: WRITE8(cpu->gbr + (opcode & 0xff), r[0]); break;
		case 0x1: WRITE16(cpu->gbr + (opcode & 0xff) * 2, r[0]); break;
		case 0x2: WRITE32(cpu->gbr + (opcode & 0xff) * 4, r[0]); break;
		case 0x4: READ8(value, cpu->gbr + (opcode & 0xff)); r[0] = (uint32_t) (int32_t) (int8_t) value; break;
		case 0x5: READ16(value, cpu->gbr + (opcode & 0xff) * 2); r[0] = (uint32_t) (int32_t) (int16_t) value; break;
		case 0x6: READ32(value, cpu->gbr + (opcode & 0xff) * 4); r[0] = value; break;
		case 0x7: r[0] = (CODE_BASE & ~3u) + (opcode & 0xff) * 4; break;
		case 0x8: t = !(r[0] & (opcode & 0xff)); break;
		case 0x9: r[0] &= opcode & 0xff; break;
		case 0xa: r[0] ^= opcode & 0xff; break;
		case 0xb: r[0] |= opcode & 0xff; break;
		default: goto SLOW;
	}
	NEXT(1);
OP(d0): NEAR_CODE(); READ_CODE32(value, (CODE_BASE & ~3u) + (opcode & 0xff) * 4); r[n] = value; NEXT(1);
OP(e0): r[n] = (uint32_t) (int32_t) (int8_t) opcode; NEXT(1);
