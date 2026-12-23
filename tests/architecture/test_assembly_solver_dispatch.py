# SPDX-License-Identifier: LGPL-2.1-or-later
"""Solver status refreshes must be admitted and dispatched safely."""
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
GUI = ROOT / "src/Mod/Assembly/Gui"


def test_solver_refresh_dispatch_contract():
    source = (GUI / "ViewProviderAssembly.cpp").read_text()
    edit = source.split("bool ViewProviderAssembly::setEdit(int mode)", 1)[1].split(
        "void ViewProviderAssembly::unsetEdit(int mode)", 1)[0]
    assert "requestSolverRefresh =" in edit
    request = edit.split("requestSolverRefresh =", 1)[1].split(
        "connectSolverUpdate =", 1)[0]
    assert "[session]" in request
    assert "session->request()" in request
    assert "App::DocumentWouldBlock::isGuiThread()" in request
    assert "Gui::scheduleGuiSingleShot(0" in request
    assert "deliverSolverRefresh(session)" in request
    assert "UpdateSolverInformation()" not in request
    delivery = source.split("void ViewProviderAssembly::deliverSolverRefresh(", 1)[1].split(
        "void ViewProviderAssembly::onWorkbenchActivated(", 1)[0]
    assert "getDocument(session->documentName.c_str())" in delivery
    assert "getObject(session->objectName.c_str())" in delivery
    assert "session->pending()" in delivery
    assert "view->solverRefreshSession == session" in delivery
    assert "view->isInEditMode()" in delivery
    assert "session->consume()" in delivery
    assert delivery.index("refresh.acquired()") < delivery.index("UpdateSolverInformation()")
    assert "deferLivePresentationUpdates()" in delivery
    assert "Gui::scheduleGuiSingleShot(10" in delivery
    assert edit.index("solverRefreshSession = session") < edit.index("updateTaskPanel(true)")
    panel = source.split("void ViewProviderAssembly::updateTaskPanel(bool show)", 1)[1]
    assert "requestSolverRefresh()" in panel
    assert "UpdateSolverInformation()" not in panel
    unset = source.split("void ViewProviderAssembly::unsetEdit(int mode)", 1)[1].split(
        "void ViewProviderAssembly::slotActivatedVP", 1)[0]
    assert unset.index("solverRefreshSession->cancel()") < unset.index("unsetDragger()")
    assert unset.index("connectSolverUpdate.disconnect()") < unset.index("if (!activeView)")
