using System.Collections.Specialized;
using Avalonia.Controls;
using Avalonia.Threading;
using IsleCompanion.App.ViewModels.Admin;

namespace IsleCompanion.App.Views.Admin;

/// <summary>
/// Shared auto-scroll code-behind for ServerLogView/ModLogView/MixedLogView
/// — same pattern as PluginLogStreamView.axaml.cs, factored out since all
/// three views are otherwise near-identical. Each concrete view's .axaml
/// must name its ScrollViewer "LogScrollViewer" for this to find it.
///
/// Not instantiated directly (no matching .axaml of its own) — ViewLocator
/// resolves concrete types (Views.Admin.ServerLogView, etc.) by name
/// against their ViewModel counterparts, this is purely a shared base.
/// </summary>
public abstract class LogTailViewBase : UserControl
{
    public LogTailViewBase()
    {
        DataContextChanged += OnDataContextChanged;
    }

    private void OnDataContextChanged(object? sender, EventArgs e)
    {
        if (DataContext is LogTailViewModelBase vm)
        {
            vm.LogLines.CollectionChanged -= OnLogLinesChanged; // avoid a duplicate subscription if this fires more than once for the same vm
            vm.LogLines.CollectionChanged += OnLogLinesChanged;
        }
    }

    private void OnLogLinesChanged(object? sender, NotifyCollectionChangedEventArgs e)
    {
        // Dispatcher.Post rather than a direct call — same reasoning as
        // PluginLogStreamView.axaml.cs: lets the layout pass for the
        // newly added item complete before ScrollToEnd() runs.
        var scrollViewer = this.FindControl<ScrollViewer>("LogScrollViewer");
        if (scrollViewer is not null)
            Dispatcher.UIThread.Post(() => scrollViewer.ScrollToEnd());
    }
}
