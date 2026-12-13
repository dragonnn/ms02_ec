// SPDX-License-Identifier: GPL-2.0-only
// Simulate the first real MS-02 sample, including the CPU fan low byte 0xff.
DefinitionBlock ("", "SSDT", 2, "TEST", "MS02EC", 1)
{
    Scope (\_SB)
    {
        Device (PC00)
        {
            Name (_HID, "TST0001")
            Device (LPCB)
            {
                Name (_HID, "TST0002")
                Device (H_EC)
                {
                    Name (_HID, "TST0003")
                    Mutex (PMMT, 0)
#ifdef OVERHEAT
                    Name (CNT0, Zero)
#endif
                    Method (EC2R, 2, Serialized)
                    {
                        If (Arg0 == 0xDD)
                        {
                            If (Arg1 == 0x20)
                            {
#ifdef OVERHEAT
                                Increment (CNT0)
                                If (CNT0 > One) { Return (90) }
#endif
                                Return (48)
                            }
                            If (Arg1 == 0x21) { Return (33) }
                        }
                        If (Arg0 == 0xD5)
                        {
                            If (Arg1 == 0x19) { Return (0x04) }
                            If (Arg1 == 0x18) { Return (0xFF) }
                            If (Arg1 == 0x17) { Return (0x07) }
                            If (Arg1 == 0x16) { Return (0x6D) }
                            If (Arg1 == 0x15) { Return (0x02) }
                            If (Arg1 == 0x14) { Return (0xE9) }
                        }
                        Return (0x100)
                    }
                }
            }
        }
    }
}
