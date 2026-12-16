#pragma once

#include "LeaseRenewer.hpp"
#include "ai/ModelClient.hpp"
#include "generation/Generation.hpp"

namespace generation::detail
{
void FinishInterrupted(history::History &history, const history::GenerationRef &generation,
                       const history::Message &message, bool manual_stop, Output &output);
void Execute(history::History &history, const quota::Ledger &quota, const history::GenerationRef &generation,
             const history::Turn &turn, const ai::ModelClient &client, const ai::ChatRequest &request,
             Output &output, LeaseRenewer::Handle &lease, bool credential_enabled);
} // namespace generation::detail
