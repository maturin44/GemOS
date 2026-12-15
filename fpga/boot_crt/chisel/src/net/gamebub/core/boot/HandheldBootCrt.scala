package net.gamebub.core.boot

import chisel3._
import chisel3.util._
import lib.mem.{MemoryInterface, MemoryMap, RegisterMap}
import net.gamebub.framework.Core
import net.gamebub.framework.interface._
import platform.handheld.HandheldTop

class CrtAudioSynth(clkHz: Int) extends ExtModule(Map(
  "CLK_HZ" -> clkHz
)) {
  val io = FlatIO(new Bundle {
    val clk         = Input(Clock())
    val reset       = Input(Reset())
    val reg_enable  = Input(Bool())
    val reg_write   = Input(Bool())
    val reg_addr    = Input(UInt(16.W))
    val reg_wdata   = Input(UInt(32.W))
    val reg_rdata   = Output(UInt(32.W))
    val reg_done    = Output(Bool())
    val audio_left  = Output(SInt(16.W))
    val audio_right = Output(SInt(16.W))
  })
}

/// Custom GemOS Pip-Boy CRT menu bitstream (boot_crt.bit.hs).
/// Preserves 100% of upstream HandheldBoot (full-depth 16-bit overlay, HDMI,
/// PicoRV32, 64 KiB CPU RAM, TX/RX FIFOs, PMOD, Cartridge & Link ports, and
/// dummy 0x00 logo registers) and adds a hardware CRT audio synthesizer at
/// 0x0700_0000 wired into AudioV0.
class HandheldBootCrt extends Module with Core {
  val mmcmVcoHz = 50_000_000.toDouble / 3 * 56.375
  val displayDivider = (mmcmVcoHz / ClocksV0.getClockDisplayHz(1.0 / 60.0)._1).floor.toInt
  val sysClkHz = (mmcmVcoHz / 56).toInt

  val io = IO(new Bundle {
    val clocks = new ClocksV0(
      clockSystemHz = sysClkHz,
      clockDisplayHz = (mmcmVcoHz / displayDivider).toInt,
      clockSpiHz = (mmcmVcoHz / 6).toInt,
    )
    val video = new VideoV0(
      videoWidth = 45,
      videoHeight = 30,
      colorDepthR = 5,
      colorDepthG = 5,
      colorDepthB = 5,
      framePeriod = 1.0 / 60.0,
    )
    val audio = new AudioV0()
    val host = new HostV0()
    val pmod = new PmodV0()
    val cartridge = new CartridgePortV0()
    val link = new LinkPortV0()
  })
  HandheldTop.overlayFullDepth = true

  // Main MMCM (exact sys & display clocks as stock boot.bit.hs; SPI /6 = 156.60 MHz for generous read margin)
  val mmcm = Module(new Mmcm(
    clockInHz = 50_000_000,
    divide = 3,
    multiply = 56.375,
    outputs = Seq(
      (56, 0.0),             // System (~16.778 MHz)
      (displayDivider, 0.0), // Display (~26.10 MHz)
      (6, 0.0),              // Host SPI (~156.60 MHz, ~9.8x 16 MHz QSPI / ~15.7x 10 MHz reads)
    )
  ))
  mmcm.io.clockIn := io.clocks.clockIn50M
  io.clocks.clockOutSystem := mmcm.io.clockOuts(0)
  io.clocks.clockOutDisplay := mmcm.io.clockOuts(1)
  io.clocks.clockOutSpi := mmcm.io.clockOuts(2)
  io.clocks.locked := mmcm.io.locked

  // Host command interface (unused by boot core, matching stock)
  io.host.commandHost.busy := false.B
  io.host.commandHost.done := io.host.commandHost.request
  io.host.commandHost.error := true.B
  io.host.commandCore.request := false.B

  // Lightweight 60 Hz black background canvas behind the 100%-opaque 360x240 overlay
  // + stub 0x00 logo registers so core_launcher.cpp REG_LOGO_ANIM/REG_LOGO_Y writes succeed cleanly.
  val logoRegisters = Wire(new MemoryInterface(addressWidth = 16, dataWidth = 32))
  val regLogoAnim = RegInit(0.U(32.W))
  val regLogoY = RegInit(480.U(32.W))
  logoRegisters <> RegisterMap(
    addressWidth = 8,
    dataWidth = 32,
    entries = Seq(
      0x0 -> RegisterMap.Entry.rw(regLogoAnim),
      0x4 -> RegisterMap.Entry.rw(regLogoY),
    )
  )
  val regVidX = RegInit(0.U(6.W))
  val regVidY = RegInit(0.U(5.W))
  val (_, vidFrame) = Counter(true.B, sysClkHz / 60)
  io.video.dataEnable := false.B
  io.video.hblank := false.B
  io.video.vblank := false.B
  io.video.data.r := 0.U
  io.video.data.g := 0.U
  io.video.data.b := 0.U
  when (regVidY === io.video.videoHeight.U) {
    io.video.vblank := true.B
  } .elsewhen (regVidX === io.video.videoWidth.U) {
    io.video.hblank := true.B
    regVidX := 0.U
    regVidY := regVidY + 1.U
  } .otherwise {
    io.video.dataEnable := true.B
    regVidX := regVidX + 1.U
  }
  when (vidFrame) {
    regVidX := 0.U
    regVidY := 0.U
  }

  // Pip-Boy CRT hardware audio synthesizer (0x0700_0000)
  val crtAudioInterface = Wire(new MemoryInterface(addressWidth = 16, dataWidth = 32))
  val crtAudio = Module(new CrtAudioSynth(sysClkHz))
  crtAudio.io.clk := clock
  crtAudio.io.reset := reset
  crtAudio.io.reg_enable := crtAudioInterface.enable
  crtAudio.io.reg_write := crtAudioInterface.write
  crtAudio.io.reg_addr := crtAudioInterface.address
  crtAudio.io.reg_wdata := crtAudioInterface.dataWrite
  crtAudioInterface.dataRead := crtAudio.io.reg_rdata
  crtAudioInterface.done := crtAudio.io.reg_done
  io.audio.left := crtAudio.io.audio_left
  io.audio.right := crtAudio.io.audio_right

  // CPU / Host communication
  val txQueue = Module(new Queue(UInt(8.W), 4096, useSyncReadMem = true))
  txQueue.io.deq.ready := false.B
  txQueue.io.enq.valid := false.B
  txQueue.io.enq.bits := DontCare

  val rxQueue = Module(new Queue(UInt(8.W), 4096, useSyncReadMem = true))
  rxQueue.io.deq.ready := false.B
  rxQueue.io.enq.valid := false.B
  rxQueue.io.enq.bits := DontCare

  val registerInterface = Wire(new MemoryInterface(addressWidth = 16, dataWidth = 32))
  val hostMemInterface = Wire(new MemoryInterface(addressWidth = 16, dataWidth = 32))
  val hostFifoInterface = Wire(new MemoryInterface(addressWidth = 24, dataWidth = 32))
  val memoryMap = MemoryMap(
    addressWidth = 32,
    dataWidth = 32,
    entries = Seq(
      0x00.U(8.W) -> logoRegisters,
      0x04.U(8.W) -> registerInterface,
      0x05.U(8.W) -> hostMemInterface,
      0x06.U(8.W) -> hostFifoInterface,
      0x07.U(8.W) -> crtAudioInterface,
    )
  )
  io.host.mem.unsafe :<>= memoryMap.unsafe
  memoryMap.writeStrobe := "b1111".U

  val regTxQueueReadLimit = RegInit(0.U(16.W))
  val regCpuResetN = RegInit(false.B)
  val cpuTrap = Wire(Bool())
  val regLastCpuPc = RegInit(0.U(32.W))
  val cartPowerOn = Wire(Bool())
  registerInterface <> RegisterMap(
    addressWidth = 16,
    dataWidth = 32,
    entries = Seq(
      0x0   -> RegisterMap.Entry.rw(regCpuResetN),
      0x4   -> RegisterMap.Entry.r(cpuTrap),
      0x8   -> RegisterMap.Entry.r(regLastCpuPc),
      0x100 -> RegisterMap.Entry.r(txQueue.io.count),
      0x104 -> RegisterMap.Entry.w(regTxQueueReadLimit),
      0x110 -> RegisterMap.Entry.r(rxQueue.io.count),
      0x120 -> RegisterMap.Entry.r(cartPowerOn),
    )
  )

  // Host FIFO
  val hostFifoBusy = RegInit(false.B)
  hostFifoInterface.dataRead := DontCare
  hostFifoInterface.done := hostFifoBusy
  when (hostFifoBusy) {
    hostFifoBusy := false.B
    when (hostFifoInterface.write) {
      rxQueue.io.enq.valid := true.B
      rxQueue.io.enq.bits := hostFifoInterface.dataWrite
    } .otherwise {
      when (regTxQueueReadLimit > 0.U) {
        txQueue.io.deq.ready := true.B
        hostFifoInterface.dataRead := txQueue.io.deq.bits
        regTxQueueReadLimit := regTxQueueReadLimit - 1.U
      }
    }
  } .elsewhen (hostFifoInterface.enable) {
    hostFifoBusy := true.B
  }

  // 64 KiB read/write memory, 32-bit words with byte mask (shared by Host & PicoRV32)
  val cpuMem = {
    val mem = SRAM.masked(16 * 1024, Vec(4, UInt(8.W)), numReadPorts = 0, numWritePorts = 0, numReadwritePorts = 2)
    val memHostPort = mem.readwritePorts(0)
    val memDevicePort = mem.readwritePorts(1)

    memHostPort.enable := hostMemInterface.enable
    memHostPort.address := hostMemInterface.address >> 2
    memHostPort.isWrite := hostMemInterface.write
    memHostPort.mask.get := VecInit(true.B, true.B, true.B, true.B)
    memHostPort.writeData := hostMemInterface.dataWrite.asTypeOf(memHostPort.writeData)
    hostMemInterface.dataRead := memHostPort.readData.asUInt
    hostMemInterface.done := RegNext(memHostPort.enable)

    memDevicePort
  }

  // CPU peripherals (100% identical to upstream HandheldBoot)
  val regPeriphPmodOut = RegInit(0.U(4.W))
  val regPeriphPmodDir = RegInit(0.U(4.W))
  val regPeriphPmodIn = Reg(UInt(4.W))

  val regPeriphCartIn = RegInit(0.U(30.W))
  val regPeriphCartOut = RegInit(0.U(30.W))
  val regPeriphCartDir = RegInit(0.U(6.W))
  val regPeriphCartEn = RegInit(0.U(1.W))
  val regPeriphCartSwitch = RegInit(0.U(1.W))

  val regPeriphLinkOut = RegInit(0.U(4.W))
  val regPeriphLinkDir = RegInit(0.U(4.W))
  val regPeriphLinkIn = Reg(UInt(4.W))

  val cpuPeriph = RegisterMap(
    addressWidth = 16,
    dataWidth = 32,
    entries = Seq(
      // Host communication
      0x0100 -> RegisterMap.Entry.r(txQueue.io.count),
      0x0104 -> RegisterMap.Entry(
        width = 8,
        read = RegisterMap.ReadFn(),
        write = RegisterMap.WriteFn((write: Bool, data: UInt) => {
          txQueue.io.enq.valid := write
          txQueue.io.enq.bits := data
        }),
      ),
      0x0110 -> RegisterMap.Entry.r(rxQueue.io.count),
      0x0114 -> RegisterMap.Entry(
        width = 8,
        read = RegisterMap.ReadFn((read: Bool) => {
          when (read) {
            rxQueue.io.deq.ready := true.B
          }
          rxQueue.io.deq.bits
        }),
        write = RegisterMap.WriteFn(),
      ),
      // GPIO: PMOD
      0x0200 -> RegisterMap.Entry.w(regPeriphPmodDir),
      0x0204 -> RegisterMap.Entry.w(regPeriphPmodOut),
      0x0208 -> RegisterMap.Entry.r(regPeriphPmodIn),
      // GPIO: Cart
      0x0300 -> RegisterMap.Entry.rw(regPeriphCartDir),
      0x0304 -> RegisterMap.Entry(width = 6, read = RegisterMap.ReadFn(),
        write = RegisterMap.WriteFn((write: Bool, data: UInt) => {
          when (write) {
            regPeriphCartDir := regPeriphCartDir | data
          }
        }),
      ),
      0x0308 -> RegisterMap.Entry(width = 6, read = RegisterMap.ReadFn(),
        write = RegisterMap.WriteFn((write: Bool, data: UInt) => {
          when (write) {
            regPeriphCartDir := regPeriphCartDir & (~data).asUInt
          }
        }),
      ),
      0x0310 -> RegisterMap.Entry.rw(regPeriphCartOut),
      0x0314 -> RegisterMap.Entry(width = 30, read = RegisterMap.ReadFn(),
        write = RegisterMap.WriteFn((write: Bool, data: UInt) => {
          when (write) {
            regPeriphCartOut := regPeriphCartOut | data
          }
        }),
      ),
      0x0318 -> RegisterMap.Entry(width = 30, read = RegisterMap.ReadFn(),
        write = RegisterMap.WriteFn((write: Bool, data: UInt) => {
          when (write) {
            regPeriphCartOut := regPeriphCartOut & (~data).asUInt
          }
        }),
      ),
      0x0320 -> RegisterMap.Entry.r(regPeriphCartIn),
      0x0380 -> RegisterMap.Entry.rw(regPeriphCartEn),
      0x0384 -> RegisterMap.Entry.r(regPeriphCartSwitch),
      // GPIO: Link
      0x0400 -> RegisterMap.Entry.rw(regPeriphLinkDir),
      0x0410 -> RegisterMap.Entry.rw(regPeriphLinkOut),
      0x0420 -> RegisterMap.Entry.r(regPeriphLinkIn),
    )
  )

  io.pmod.out := regPeriphPmodOut
  io.pmod.dir := regPeriphPmodDir
  regPeriphPmodIn := RegNext(io.pmod.in)

  io.cartridge.enabled := regPeriphCartEn
  cartPowerOn := regPeriphCartEn
  io.cartridge.bank0Out := regPeriphCartOut(23, 16)
  io.cartridge.bank1Out := regPeriphCartOut(15, 8)
  io.cartridge.bank2Out := regPeriphCartOut(7, 0)
  io.cartridge.bank3Out := regPeriphCartOut(27, 24)
  io.cartridge.pin30Out := regPeriphCartOut(28)
  io.cartridge.pin31Out := regPeriphCartOut(29)
  io.cartridge.bank0Dir := regPeriphCartDir(2)
  io.cartridge.bank1Dir := regPeriphCartDir(1)
  io.cartridge.bank2Dir := regPeriphCartDir(0)
  io.cartridge.bank3Dir := regPeriphCartDir(3)
  io.cartridge.pin30Dir := regPeriphCartDir(4)
  io.cartridge.pin31Dir := regPeriphCartDir(5)
  regPeriphCartIn := RegNext(Cat(
    io.cartridge.pin31In,
    io.cartridge.pin30In,
    io.cartridge.bank3In,
    io.cartridge.bank0In,
    io.cartridge.bank1In,
    io.cartridge.bank2In,
  ))
  regPeriphCartSwitch := RegNext(io.cartridge.switch)

  io.link.soOut := regPeriphLinkOut(3)
  io.link.siOut := regPeriphLinkOut(2)
  io.link.sdOut := regPeriphLinkOut(1)
  io.link.scOut := regPeriphLinkOut(0)
  io.link.soDir := regPeriphLinkDir(3)
  io.link.siDir := regPeriphLinkDir(2)
  io.link.sdDir := regPeriphLinkDir(1)
  io.link.scDir := regPeriphLinkDir(0)
  regPeriphLinkIn := RegNext(Cat(
    io.link.soIn,
    io.link.siIn,
    io.link.sdIn,
    io.link.scIn,
  ))

  // PicoRV32 core
  val cpu = Module(new picorv32)
  cpu.io.clk := clock
  cpu.io.resetn := regCpuResetN
  cpuTrap := cpu.io.trap

  val cpuMemRegion = cpu.io.mem_la_addr(31, 24)

  cpuMem.enable := (cpuMemRegion === 0.U) && (cpu.io.mem_la_read || cpu.io.mem_la_write)
  cpuMem.address := cpu.io.mem_la_addr(15, 2)
  cpuMem.isWrite := cpu.io.mem_la_write
  cpuMem.mask.get := cpu.io.mem_la_wstrb.asTypeOf(cpuMem.mask.get)
  cpuMem.writeData := cpu.io.mem_la_wdata.asTypeOf(cpuMem.writeData)
  val didMemAccess = RegNext(cpuMem.enable)

  cpuPeriph.enable := (cpuMemRegion === 2.U) && (cpu.io.mem_la_read || cpu.io.mem_la_write)
  cpuPeriph.write := cpu.io.mem_la_write
  cpuPeriph.address := cpu.io.mem_la_addr
  cpuPeriph.dataWrite := cpu.io.mem_la_wdata
  cpuPeriph.writeStrobe := DontCare
  val didPeriphAccess = RegNext(cpuPeriph.enable)
  val regPeriphRead = RegNext(cpuPeriph.dataRead)

  cpu.io.mem_rdata := 0.U
  cpu.io.mem_ready := true.B
  when (didMemAccess) {
    cpu.io.mem_rdata := cpuMem.readData.asUInt
  } .elsewhen (didPeriphAccess) {
    cpu.io.mem_rdata := regPeriphRead
  }
  when (cpu.io.mem_valid && cpu.io.mem_instr) {
    regLastCpuPc := cpu.io.mem_addr
  }
}
