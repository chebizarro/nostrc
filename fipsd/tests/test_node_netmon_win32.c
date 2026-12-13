/* IP Helper for test_node_netmon.c's Windows change scenario, in a
 * translation unit of its own for the reason ifinfo_win32.h gives. */
#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

bool test_netmon_elevated(void);
uint32_t test_netmon_loopback_address(bool add, const uint8_t ip[16], uint32_t *index);

bool test_netmon_elevated(void)
{
    HANDLE token = NULL;
    TOKEN_ELEVATION e = {0};
    DWORD n = 0;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    bool ok = GetTokenInformation(token, TokenElevation, &e, sizeof e, &n) && e.TokenIsElevated;
    CloseHandle(token);
    return ok;
}

/* Adds (or removes) `ip`/128 on the software loopback interface, whose
 * index goes in *index. The address is preferred at once (no DAD) and lives
 * 60 s, so one left behind by a dead test expires on its own. */
uint32_t test_netmon_loopback_address(bool add, const uint8_t ip[16], uint32_t *index)
{
    MIB_IF_TABLE2 *table = NULL;
    DWORD code = GetIfTable2(&table);
    if (code) return code;
    MIB_UNICASTIPADDRESS_ROW row;
    InitializeUnicastIpAddressEntry(&row);
    code = ERROR_NOT_FOUND;
    for (ULONG i = 0; i < table->NumEntries; ++i)
        if (table->Table[i].Type == IF_TYPE_SOFTWARE_LOOPBACK) {
            row.InterfaceLuid = table->Table[i].InterfaceLuid;
            *index = table->Table[i].InterfaceIndex;
            code = 0;
            break;
        }
    FreeMibTable(table);
    if (code) return code;
    row.Address.Ipv6.sin6_family = AF_INET6;
    memcpy(&row.Address.Ipv6.sin6_addr, ip, 16);
    row.OnLinkPrefixLength = 128;
    row.DadState = IpDadStatePreferred;
    row.ValidLifetime = row.PreferredLifetime = 60;
    row.SkipAsSource = TRUE;
    return add ? CreateUnicastIpAddressEntry(&row) : DeleteUnicastIpAddressEntry(&row);
}
#endif
