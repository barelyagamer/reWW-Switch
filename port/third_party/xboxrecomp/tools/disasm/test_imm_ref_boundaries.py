"""Weak immediate references must not split an existing instruction stream."""
import struct
from tools.disasm.test_decode_at import _engine, BASE
from tools.disasm.functions import FunctionDetector

def detector(tail, target_offset):
    data = b'\xb8' + struct.pack('<I', BASE + target_offset) + b'\xc3' + b'\x90'*4 + tail
    engine, section = _engine(BASE, data)
    engine.image.read_bytes_at_va = lambda addr, size: data[addr-BASE:addr-BASE+size]
    for insn in engine._cs.disasm(data, BASE):
        engine.instructions[insn.address] = engine._classify_instruction(insn)
    det = FunctionDetector(engine, engine.image, None, None)
    return det, section, BASE + target_offset

def test_immediate_inside_memory_operand_is_not_a_function():
    # test [esi+edx*4+0x1018],ebx; ret. Offset +1 also happens to decode to ret.
    det, sec, target = detector(bytes.fromhex('859c9618100000c3'), 11)
    assert det.engine.probes_as_returning_body(target)
    det._pass_imm_ref_targets([sec])
    assert target not in det._candidates

def test_real_prologue_can_realign_an_overlapping_sweep():
    # Sweep sees mov eax,0xc3ec8b55; the referenced entry is push ebp;mov ebp,esp;ret.
    det, sec, target = detector(bytes.fromhex('b8558becc3c3'), 11)
    assert det.engine.instruction_covering(target) is not None
    det._pass_imm_ref_targets([sec])
    assert target in det._candidates

def test_instruction_boundary_remains_a_candidate():
    det, sec, target = detector(bytes.fromhex('558becc3'), 10)
    det._pass_imm_ref_targets([sec])
    assert target in det._candidates

def test_constant_return_stub_can_realign_an_overlapping_sweep():
    det, sec, target = detector(bytes.fromhex('b9b878563412c3'), 11)
    assert det.engine.instruction_covering(target) is not None
    det._pass_imm_ref_targets([sec])
    assert target in det._candidates

def test_virtual_dispatch_thunk_can_realign_an_overlapping_sweep():
    det, sec, target = detector(bytes.fromhex('b98b01ff6010c3'), 11)
    assert det.engine.instruction_covering(target) is not None
    det._pass_imm_ref_targets([sec])
    assert target in det._candidates

def test_number_inside_a_routine_accepted_in_the_same_pass():
    # reT2T 0x0006A8A0: xorps xmm0,xmm0 / movss xmm1,[0x58562c] / ret, its own address and the one of
    # the 57 (push edi) inside the xorps both taken as immediates. Only the first is a routine.
    body = bytes.fromhex('0f57c0f30f100d2c565800c3')
    data = (b'\xb8' + struct.pack('<I', BASE + 16) + b'\xb8' + struct.pack('<I', BASE + 17) + b'\xc3' + b'\x90'*5 + body)
    engine, section = _engine(BASE, data)
    engine.image.read_bytes_at_va = lambda addr, size: data[addr-BASE:addr-BASE+size]
    for insn in engine._cs.disasm(data[:16], BASE):
        engine.instructions[insn.address] = engine._classify_instruction(insn)
    engine.probes_as_prologue = lambda addr: addr == BASE + 17
    det = FunctionDetector(engine, engine.image, None, None)
    det._pass_imm_ref_targets([section])
    assert BASE + 16 in det._candidates
    assert BASE + 17 not in det._candidates
