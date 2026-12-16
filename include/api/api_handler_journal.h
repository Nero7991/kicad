/*
 * This program source code file is part of KiCad, a free EDA CAD application.
 *
 * Copyright The KiCad Developers, see AUTHORS.txt for contributors.
 *
 * This program is free software: you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the
 * Free Software Foundation, either version 3 of the License, or (at your
 * option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#pragma once

#include <functional>
#include <map>
#include <memory>

#include <api/api_handler.h>
#include <api/common/commands/journal_commands.pb.h>
#include <api/common/types/base_types.pb.h>
#include <edit_journal.h>

class JOURNAL_APPLIER;

using namespace kiapi::common::commands;


/**
 * What the journal API needs from one editor.  The editor's journal hooks fill this in, so the
 * handler never touches the editor frame itself.
 */
struct API_JOURNAL_BINDING
{
    EDIT_JOURNAL::EDITOR               editor = EDIT_JOURNAL::EDITOR::PCB;
    kiapi::common::types::DocumentType documentType = kiapi::common::types::DOCTYPE_PCB;

    /// True if the document (already known to be of documentType) is the open one.
    std::function<bool( const kiapi::common::types::DocumentSpecifier& )> isOpenDocument;

    /// The project's journal file; empty for an unnamed design.
    std::function<wxString()> journalPath;

    /// The journal currently recording, or nullptr.
    std::function<EDIT_JOURNAL*()> liveJournal;

    /// A fresh applier for rebuilding the design.
    std::function<std::unique_ptr<JOURNAL_APPLIER>()> makeApplier;

    /// Boards only: refill the zones of the rebuilt design.
    std::function<void( JOURNAL_APPLIER& )> refillZones;

    /// kicad-cli; empty to look it up next to the running program.
    wxString cliPath;
};


/**
 * IPC API commands for the edit journal (see journal_commands.proto).  One instance per editor;
 * requests for another editor's document type are passed on.
 */
class API_HANDLER_JOURNAL : public API_HANDLER
{
public:
    explicit API_HANDLER_JOURNAL( API_JOURNAL_BINDING aBinding );
    ~API_HANDLER_JOURNAL() override;

    /// kicad-cli next to the running program, following the macOS bundle layout.
    static wxString FindKicadCli();

    struct VIDEO_JOB;

private:
    HANDLER_RESULT<JournalInfoResponse> handleGetInfo( const HANDLER_CONTEXT<GetJournalInfo>& aCtx );

    HANDLER_RESULT<JournalEventsResponse> handleGetEvents( const HANDLER_CONTEXT<GetJournalEvents>& aCtx );

    HANDLER_RESULT<JournalEventChangesResponse>
    handleGetEventChanges( const HANDLER_CONTEXT<GetJournalEventChanges>& aCtx );

    HANDLER_RESULT<JournalStateResponse> handleGetState( const HANDLER_CONTEXT<GetJournalState>& aCtx );

    HANDLER_RESULT<JournalVideoJobResponse> handleStartVideo( const HANDLER_CONTEXT<StartJournalVideo>& aCtx );

    HANDLER_RESULT<JournalVideoStatusResponse>
    handleGetVideoStatus( const HANDLER_CONTEXT<GetJournalVideoStatus>& aCtx );

    /// AS_UNHANDLED for another editor's document, AS_BAD_REQUEST for one that is not open.
    HANDLER_RESULT<bool> checkDocument( const kiapi::common::types::DocumentSpecifier& aDocument ) const;

    /// Flush the live journal and return the journal file to read, or an error.
    HANDLER_RESULT<wxString> readablePath();

private:
    API_JOURNAL_BINDING                            m_binding;
    std::map<uint32_t, std::shared_ptr<VIDEO_JOB>> m_jobs;
};
