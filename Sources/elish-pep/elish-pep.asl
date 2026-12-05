// SPDX-License-Identifier: MIT
DefinitionBlock ("elish-pep.aml", "SSDT", 2, "ELISH ", "ELISPEP ", 1)
{
    Scope (\_SB)
    {
        Device (EPEP)
        {
            Name (_HID, "ELIS0002")
            Name (_UID, Zero)
            Method (_STA, 0, NotSerialized)
            {
                Return (0x0F)
            }
        }
    }
}
