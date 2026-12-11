using Avalonia.Controls;
using Avalonia.Controls.Templates;
using IsleCompanion.App.ViewModels;

namespace IsleCompanion.App;

/// <summary>
/// Resolves View for a given ViewModel by string-replacing "ViewModel" -> "View"
/// in the full type name (standard Avalonia MVVM template convention).
/// </summary>
public sealed class ViewLocator : IDataTemplate
{
    public Control? Build(object? data)
    {
        if (data is null) return null;

        var name = data.GetType().FullName!.Replace("ViewModel", "View");
        var type = Type.GetType(name);

        if (type is not null)
            return (Control)Activator.CreateInstance(type)!;

        return new TextBlock { Text = "View not found: " + name };
    }

    public bool Match(object? data) => data is ViewModelBase;
}
