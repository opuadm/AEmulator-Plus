package app.aemu.ui

import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.material3.ListItem
import androidx.compose.material3.ListItemDefaults
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.unit.dp

/**
 * A full setting item for an action (export, import, browse, reset): title, a description of what it does, the result of the
 * last run underneath, and the button on the right. The same shape as the OTA and partition import items.
 */
@Composable
internal fun SettingAction(
    title: String,
    description: String,
    button: String,
    enabled: Boolean = true,
    message: String? = null,
    destructive: Boolean = false,
    onClick: () -> Unit,
) {
    val accent = if (destructive) MaterialTheme.colorScheme.error else Color.Unspecified
    ListItem(
        modifier = Modifier.fillMaxWidth(),
        headlineContent = { Text(title, color = accent) },
        supportingContent = {
            Column {
                Text(description)
                message?.let { Text(it, style = MaterialTheme.typography.bodySmall, modifier = Modifier.padding(top = 4.dp)) }
            }
        },
        trailingContent = { TextButton(enabled = enabled, onClick = onClick) { Text(button, color = accent) } },
        colors = ListItemDefaults.colors(containerColor = Color.Transparent),
    )
}
