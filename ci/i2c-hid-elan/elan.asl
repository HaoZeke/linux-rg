/*
 * The HID-over-I2C devices of the Latitude 5340 for a QEMU guest. QEMU names
 * the PCI functions 00:15.0 and 00:15.1 SA8 and SA9.
 */
DefinitionBlock ("", "SSDT", 2, "LINRG", "ELANBUS", 1)
{
    External (\_SB.PCI0.SA8, DeviceObj)
    External (\_SB.PCI0.SA9, DeviceObj)

    Scope (\_SB.PCI0.SA8)
    {
        Device (TPL0)
        {
            Name (_HID, "ELAN900C")
            Name (_CID, "PNP0C50")
            Name (_CRS, ResourceTemplate ()
            {
                I2cSerialBusV2 (0x0010, ControllerInitiated, 400000,
                    AddressingMode7Bit, "\\_SB.PCI0.SA8")
                Interrupt (ResourceConsumer, Level, ActiveLow, Exclusive) { 20 }
            })
            Method (_DSM, 4)
            {
                If (Arg0 == ToUUID ("3cdff6f7-4267-4555-ad05-b30a3d8938de"))
                {
                    If (Arg2 == Zero) { Return (Buffer () { 0x03 }) }
                    If (Arg2 == One) { Return (One) }
                }
                Return (Buffer () { 0x00 })
            }
        }
    }

    Scope (\_SB.PCI0.SA9)
    {
        Device (TPD0)
        {
            Name (_HID, "ELAN328E")
            Name (_CID, "PNP0C50")
            Name (_CRS, ResourceTemplate ()
            {
                I2cSerialBusV2 (0x0015, ControllerInitiated, 400000,
                    AddressingMode7Bit, "\\_SB.PCI0.SA9")
                Interrupt (ResourceConsumer, Level, ActiveLow, Exclusive) { 21 }
            })
            Method (_DSM, 4)
            {
                If (Arg0 == ToUUID ("3cdff6f7-4267-4555-ad05-b30a3d8938de"))
                {
                    If (Arg2 == Zero) { Return (Buffer () { 0x03 }) }
                    If (Arg2 == One) { Return (One) }
                }
                Return (Buffer () { 0x00 })
            }
        }
    }
}
