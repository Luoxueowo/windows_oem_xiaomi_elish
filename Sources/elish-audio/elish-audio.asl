/* SPDX-License-Identifier: BSD-2-Clause-Patent */
DefinitionBlock ("", "SSDT", 2, "ELISH", "AUDIO", 0x00000001)
{
    Scope (\_SB)
    {
        Device (EAUD)
        {
            Name (_HID, "ELIS0005")
            Name (_UID, Zero)
            Method (_STA, 0, NotSerialized)
            {
                Return (0x0F)
            }
        }
    }
}
