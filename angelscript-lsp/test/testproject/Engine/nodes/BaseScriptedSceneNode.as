
// A Scene node without mesh drawing functionality.

shared abstract class BaseScriptedSceneNode : INativeBridge
{
    BaseScriptedSceneNode()
    {
      // Node proxies are created by the child classes, so we don't need to create one here.   
    }

    ~BaseScriptedSceneNode() // We know we have a valid SceneNode proxy here, so we can safely delete it.
    {
        print("Destroying Script-side SceneNode");
    }

    string getName() const
    {
        //x = int;
        return cast<const ISceneNode@>(this).getName();
    }

    void setName(const string &in name)
    {
        cast<ISceneNode@>(this).setName(name);
    }

    bool isVisible() const
    {
        return cast<const ISceneNode@>(this).isVisible();
    }

    bool isTrulyVisible() const
    {
        return cast<const ISceneNode@>(this).isTrulyVisible();
    }

    void setVisible(bool visible)
    {
        cast<ISceneNode@>(this).setVisible(visible);
    }

    ISceneNode@ getParent() const
    {
        return cast<const ISceneNode@>(this).getParent();
    }

    [[Obsolete("Use BoundingBox property instead")]]
    aabb3df getBoundingBox() const
    {
        return cast<const ISceneNode@>(this).getNodeBoundingBox();
    }

    aabb3df getTransformedBoundingBox() const
    {
        return cast<const ISceneNode@>(this).getTransformedBoundingBox();
    }

    NodeType getType() const
    {
        return cast<const ISceneNode@>(this).getType();
    }

    vector3df getPosition() const
    {
        return cast<const ISceneNode@>(this).getPosition();
    }

    void setPosition(const vector3df &in pos)
    {
        cast<ISceneNode@>(this).setPosition(pos);
    }

    vector3df getRotation() const
    {
        return cast<const ISceneNode@>(this).getRotation();
    }

    void setRotation(const vector3df &in rot)
    {
        cast<ISceneNode@>(this).setRotation(rot);
    }

    void setScale(const vector3df &in scale)
    {
        cast<ISceneNode@>(this).setScale(scale);
    }

    vector3df getScale() const
    {
        return cast<const ISceneNode@>(this).getScale();
    }

    vector3df getAbsolutePosition() const
    {
        return cast<const ISceneNode@>(this).getAbsolutePosition();
    }

    void updateAbsolutePosition()
    {
        cast<ISceneNode@>(this).updateAbsolutePosition();
    }

    matrix4 getAbsoluteTransformation() const
    {
        return cast<const ISceneNode@>(this).getAbsoluteTransformation();
    }

    void setParent(ISceneNode@ parent)
    {
        cast<ISceneNode@>(this).setParent(parent);
    }

    void addChild(ISceneNode@ child)
    {
        cast<ISceneNode@>(this).addChild(child);
    }

    void setID(int id)
    {
        cast<ISceneNode@>(this).setID(id);
    }

    int getID() const
    {
        return cast<const ISceneNode@>(this).getID();
    }

    void remove()
    {
        cast<ISceneNode@>(this).remove();
    }

    // This is optional
    /*
    void onRegisterSceneNode()
    {
        ...
        registerNodeForRendering(...);
    }
    */

    void setAutomaticCulling(ENodeCullingMode mode)
    {
        cast<ISceneNode@>(this).setAutomaticCulling(mode);
    }

    ENodeCullingMode getAutomaticCulling() const
    {
        return cast<const ISceneNode@>(this).getAutomaticCulling();
    }

    void removeAnimator(IAnimator@ animator)
    {
        cast<ISceneNode@>(this).removeAnimator(animator);
    }

    const bool opEquals(const ISceneNode@ node) const
    {
        return cast<const ISceneNode@>(this) is node;
    }

    IAnimator@ findAnimator(AnimType type)
    {
        return cast<ISceneNode@>(this).findAnimator(type);
    }

    const IAnimator@ findAnimator(AnimType type) const
    {
        return cast<const ISceneNode@>(this).findAnimator(type);
    }

    array<IAnimator@>@ getAllAnimators()
    {
        return cast<ISceneNode@>(this).getAllAnimators();
    }
 
    const array<const IAnimator@>@ getAllAnimators() const
    {
        return cast<const ISceneNode@>(this).getAllAnimators();
    }

    ISceneNode@ opImplCast()
    {
        return internal_GetNodeProxy(this);
    }

    ISceneNode@ opCast()
    {
        return internal_GetNodeProxy(this);
    }

    const ISceneNode@ opImplCast() const
    {
        return internal_GetNodeProxy(this);
    }

    const ISceneNode@ opCast() const
    {
        return internal_GetNodeProxy(this);
    }

    vector3df Position
    {
        get const
        {
            return cast<const ISceneNode@>(this).getPosition();
        }
        set
        {
            cast<ISceneNode@>(this).setPosition(value);
        }
    }

    aabb3df BoundingBox
    {
        get const
        {
            return cast<const ISceneNode@>(this).getNodeBoundingBox();
        }
        set
        {
            cast<ISceneNode@>(this).setNodeBoundingBox(value);
        }
    }

}