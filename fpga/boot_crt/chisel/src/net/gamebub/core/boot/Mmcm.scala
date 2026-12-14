package net.gamebub.core.boot

import chisel3._

/**
 * Xilinx 7-series MMCME2_ADV with buffered feedback and BUFG-buffered outputs.
 * Uses MMCME2_ADV (rather than MMCME2_BASE) so both Vivado and openXC7
 * place-and-route cleanly without wrapper translation.
 */
class Mmcm(
  clockInHz: Int,
  divide: Int,
  multiply: Double,
  outputs: Seq[(Int, Double)],
) extends RawModule {
  require(outputs.length >= 1 && outputs.length <= 7)

  val io = IO(new Bundle {
    val clockIn = Input(Clock())
    val clockOuts = Output(Vec(outputs.length, Clock()))
    val locked = Output(Bool())
  })

  private val params: Map[String, Param] = Map(
    "BANDWIDTH" -> StringParam("OPTIMIZED"),
    "CLKOUT4_CASCADE" -> StringParam("FALSE"),
    "COMPENSATION" -> StringParam("ZHOLD"),
    "STARTUP_WAIT" -> StringParam("FALSE"),
    "CLKIN1_PERIOD" -> DoubleParam(1e9 / clockInHz),
    "DIVCLK_DIVIDE" -> IntParam(divide),
    "CLKFBOUT_MULT_F" -> DoubleParam(multiply),
    "CLKFBOUT_PHASE" -> DoubleParam(0.0),
    "CLKFBOUT_USE_FINE_PS" -> StringParam("FALSE"),
  ) ++ outputs.zipWithIndex.flatMap { case ((outDivide, phase), i) =>
    val divideParam =
      if (i == 0) "CLKOUT0_DIVIDE_F" -> DoubleParam(outDivide.toDouble)
      else s"CLKOUT${i}_DIVIDE" -> IntParam(outDivide)
    val finePs =
      if (i <= 4) Seq(s"CLKOUT${i}_USE_FINE_PS" -> StringParam("FALSE"))
      else Seq.empty
    Seq(
      divideParam,
      s"CLKOUT${i}_PHASE" -> DoubleParam(phase),
      s"CLKOUT${i}_DUTY_CYCLE" -> DoubleParam(0.5),
    ) ++ finePs
  }

  private val mmcm = Module(new MMCME2_ADV(params))
  private val fbBuf = Module(new BUFG)
  fbBuf.io.I := mmcm.io.CLKFBOUT
  mmcm.io.CLKFBIN := fbBuf.io.O
  mmcm.io.CLKIN1 := io.clockIn
  mmcm.io.CLKIN2 := false.B.asClock
  mmcm.io.CLKINSEL := true.B
  mmcm.io.DADDR := 0.U
  mmcm.io.DCLK := false.B.asClock
  mmcm.io.DEN := false.B
  mmcm.io.DI := 0.U
  mmcm.io.DWE := false.B
  mmcm.io.PSCLK := false.B.asClock
  mmcm.io.PSEN := false.B
  mmcm.io.PSINCDEC := false.B
  mmcm.io.PWRDWN := false.B
  mmcm.io.RST := false.B
  io.locked := mmcm.io.LOCKED

  private val rawOuts = Seq(
    mmcm.io.CLKOUT0, mmcm.io.CLKOUT1, mmcm.io.CLKOUT2, mmcm.io.CLKOUT3,
    mmcm.io.CLKOUT4, mmcm.io.CLKOUT5, mmcm.io.CLKOUT6,
  )

  for (i <- outputs.indices) {
    val buf = Module(new BUFG)
    buf.io.I := rawOuts(i)
    io.clockOuts(i) := buf.io.O
  }
}

private class BUFG extends ExtModule {
  val io = FlatIO(new Bundle {
    val I = Input(Clock())
    val O = Output(Clock())
  })
}

private class MMCME2_ADV(params: Map[String, Param]) extends ExtModule(params) {
  val io = FlatIO(new Bundle {
    val CLKIN1 = Input(Clock())
    val CLKIN2 = Input(Clock())
    val CLKINSEL = Input(Bool())
    val CLKFBIN = Input(Clock())
    val PWRDWN = Input(Bool())
    val RST = Input(Bool())
    val DADDR = Input(UInt(7.W))
    val DCLK = Input(Clock())
    val DEN = Input(Bool())
    val DI = Input(UInt(16.W))
    val DWE = Input(Bool())
    val PSCLK = Input(Clock())
    val PSEN = Input(Bool())
    val PSINCDEC = Input(Bool())
    val CLKFBOUT = Output(Clock())
    val CLKFBOUTB = Output(Clock())
    val CLKOUT0 = Output(Clock())
    val CLKOUT0B = Output(Clock())
    val CLKOUT1 = Output(Clock())
    val CLKOUT1B = Output(Clock())
    val CLKOUT2 = Output(Clock())
    val CLKOUT2B = Output(Clock())
    val CLKOUT3 = Output(Clock())
    val CLKOUT3B = Output(Clock())
    val CLKOUT4 = Output(Clock())
    val CLKOUT5 = Output(Clock())
    val CLKOUT6 = Output(Clock())
    val DO = Output(UInt(16.W))
    val DRDY = Output(Bool())
    val PSDONE = Output(Bool())
    val CLKINSTOPPED = Output(Bool())
    val CLKFBSTOPPED = Output(Bool())
    val LOCKED = Output(Bool())
  })
}
