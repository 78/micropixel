// SPDX-License-Identifier: Apache-2.0
#pragma once

// Redirect external references in the client units only, keeping system declarations intact.
#pragma redefine_extname select candis_http3_select
#pragma redefine_extname xEventGroupWaitBits candis_http3_wait_bits
