#include "SteamNetTestPCH.h"

#include <TestFramework/Utilities/TestSetup.h>

PL_TESTFRAMEWORK_ENTRY_POINT_BEGIN("SteamNetTest", "Steam Network Driver Tests")
{
  plTestFramework::GetInstance()->SetTestTimeout(1000 * 60 * 2);
  plTestFramework::s_bCallstackOnAssert = true;
}
PL_TESTFRAMEWORK_ENTRY_POINT_END()
